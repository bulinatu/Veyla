#include "session/streaming.h"

#include <chiaki/base64.h>
#include <chiaki/common.h>
#include <chiaki/thread.h>
#include <chiaki/time.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <avrt.h>
#endif

namespace brp::session {
namespace {

void LogCallback(ChiakiLogLevel level, const char* msg, void* user) {
    if (!msg) {
        return;
    }
    if (user) {
        static_cast<Streaming*>(user)->OnChiakiLog(msg);
    }
    const char* tag = "debug";
    switch (level) {
        case CHIAKI_LOG_ERROR: tag = "error"; break;
        case CHIAKI_LOG_WARNING: tag = "warn"; break;
        case CHIAKI_LOG_INFO: tag = "info"; break;
        default: break;
    }
    std::fprintf(stderr, "[stream:%s] %s\n", tag, msg);
}

// chiaki creates its own RTP/Takion threads with default priority. On a
// hybrid CPU or a busy desktop, Windows can park the receive thread for tens
// of milliseconds while the console keeps sending; the socket then overflows
// and the session looks like packet loss even though the link is fine.
// chiaki's affinity hook runs on the new thread, so it is the right place to
// raise only the latency-critical workers.
void BoostChiakiThread(ChiakiThreadName name, void* user) {
    (void)user;
#ifdef _WIN32
    // Minimum priority that keeps the packet path scheduled without letting a
    // helper thread outrank the decoder on a small CPU. The process itself is
    // already ABOVE_NORMAL; these deltas are relative to that class.
    const DWORD cores = ::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    int priority = THREAD_PRIORITY_NORMAL;
    switch (name) {
        case CHIAKI_THREAD_NAME_TAKION:
            // RTP receive is the one thread that must not be parked while the
            // socket fills. Only large machines get the absolute highest
            // class; 2-4 core systems stay above normal.
            priority = cores >= 8 ? THREAD_PRIORITY_HIGHEST
                                 : (cores >= 4 ? THREAD_PRIORITY_ABOVE_NORMAL
                                               : THREAD_PRIORITY_NORMAL);
            break;
        case CHIAKI_THREAD_NAME_TAKION_SEND:
        case CHIAKI_THREAD_NAME_RUDP_SEND:
        case CHIAKI_THREAD_NAME_FEEDBACK:
        case CHIAKI_THREAD_NAME_SESSION:
        case CHIAKI_THREAD_NAME_CTRL:
            priority = cores >= 4 ? THREAD_PRIORITY_ABOVE_NORMAL
                                  : THREAD_PRIORITY_NORMAL;
            break;
        default:
            break;
    }
    ::SetThreadPriority(::GetCurrentThread(), priority);
#endif
}

uint32_t MapButtons(uint32_t buttons) {
    uint32_t out = 0;
    if (buttons & PadCross) out |= CHIAKI_CONTROLLER_BUTTON_CROSS;
    if (buttons & PadCircle) out |= CHIAKI_CONTROLLER_BUTTON_MOON;
    if (buttons & PadSquare) out |= CHIAKI_CONTROLLER_BUTTON_BOX;
    if (buttons & PadTriangle) out |= CHIAKI_CONTROLLER_BUTTON_PYRAMID;
    if (buttons & PadL1) out |= CHIAKI_CONTROLLER_BUTTON_L1;
    if (buttons & PadR1) out |= CHIAKI_CONTROLLER_BUTTON_R1;
    if (buttons & PadL3) out |= CHIAKI_CONTROLLER_BUTTON_L3;
    if (buttons & PadR3) out |= CHIAKI_CONTROLLER_BUTTON_R3;
    if (buttons & PadShare) out |= CHIAKI_CONTROLLER_BUTTON_SHARE;
    if (buttons & PadOptions) out |= CHIAKI_CONTROLLER_BUTTON_OPTIONS;
    if (buttons & PadPS) out |= CHIAKI_CONTROLLER_BUTTON_PS;
    if (buttons & PadTouchpad) out |= CHIAKI_CONTROLLER_BUTTON_TOUCHPAD;
    if (buttons & PadUp) out |= CHIAKI_CONTROLLER_BUTTON_DPAD_UP;
    if (buttons & PadDown) out |= CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN;
    if (buttons & PadLeft) out |= CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT;
    if (buttons & PadRight) out |= CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT;
    return out;
}

}  // namespace

Streaming::~Streaming() {
    Stop();
}

bool Streaming::OpenAudioDecoder(std::string& error) {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
    if (!codec) {
        error = "no opus decoder";
        return false;
    }
    auto* ctx = avcodec_alloc_context3(codec);
    if (!ctx) {
        error = "cannot allocate opus context";
        return false;
    }
    ctx->sample_rate = 48000;
    if (avcodec_open2(ctx, codec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        error = "cannot open opus decoder";
        return false;
    }
    opus_ctx_ = ctx;

    auto* frame = av_frame_alloc();
    if (!frame) {
        error = "cannot allocate opus frame";
        return false;
    }
    opus_frame_ = frame;
    return true;
}

bool Streaming::Start(const Profile& profile, int width, int height, int bitrate,
                      std::string& error) {
    Stop();

    if (!profile.has_console() || profile.needs_pairing()) {
        error = "console is not paired";
        return false;
    }

    static bool lib_ready = false;
    if (!lib_ready) {
        if (chiaki_lib_init() != CHIAKI_ERR_SUCCESS) {
            error = "chiaki_lib_init failed";
            return false;
        }
        lib_ready = true;
    }

    // Every session gets a fresh callback token. The token is kept alive until
    // chiaki_session_join() returns, so callbacks already in flight during
    // Stop() can still be rejected by generation and cannot touch a later
    // session on the same Streaming object.
    const std::uint64_t callback_generation = ++callback_generation_;
    callback_context_ =
        std::make_unique<CallbackContext>(CallbackContext{this, callback_generation});
    chiaki_log_init(&log_, CHIAKI_LOG_ERROR | CHIAKI_LOG_WARNING | CHIAKI_LOG_INFO,
                    &LogCallback, this);
    chiaki_thread_set_affinity_cb(&BoostChiakiThread, nullptr);

    if (audio_) {
        std::string audio_error;
        if (!OpenAudioDecoder(audio_error)) {
            std::fprintf(stderr, "[stream] audio disabled: %s\n", audio_error.c_str());
        }
    }

    host_storage_ = profile.host;
    std::memset(&info_, 0, sizeof(info_));
    info_.ps5 = profile.device_type != "PS4";
    info_.host = host_storage_.c_str();
    std::memcpy(info_.regist_key, profile.credentials.rp_regist_key.data(),
                sizeof(info_.regist_key));
    std::memcpy(info_.morning, profile.credentials.rp_key.data(), sizeof(info_.morning));

    // The requested stream rate follows the profile. This used to be hardcoded
    // to 60, which is why a 30 fps setting still arrived at 60 with duplicated
    // frames. The console may ignore the hint; the duplicate detector covers
    // that case.
    chiaki_connect_video_profile_preset(
        &info_.video_profile, CHIAKI_VIDEO_RESOLUTION_PRESET_1080p,
        profile.fps >= 50 ? CHIAKI_VIDEO_FPS_PRESET_60 : CHIAKI_VIDEO_FPS_PRESET_30);
    if (width > 1920 || height > 1080) {
        // The console's Remote Play encoder advertises 1920x1080 as its only
        // profile and aborts the stream ("AvCap failed to initialize video")
        // for anything larger. 1440p/4K is a client-side upscale, not a stream.
        std::fprintf(stderr,
                     "[stream] %dx%d requested; Remote Play caps at 1920x1080, clamping\n",
                     width, height);
        width = 1920;
        height = 1080;
    }
    if (width > 0 && height > 0) {
        info_.video_profile.width = static_cast<unsigned>(width);
        info_.video_profile.height = static_cast<unsigned>(height);
    }
    info_.video_profile.bitrate = static_cast<unsigned>(bitrate);
    // Scale the protocol receive window with the stream rate instead of
    // baking in one machine's link characteristics. 160 ms covers Wi-Fi
    // bursts and a scheduler delay; the floor keeps low-bitrate sessions
    // robust, the cap prevents a stalled decoder from accumulating seconds.
    info_.receive_window = ReceiveWindowBytes(bitrate);
    info_.video_profile.codec = CHIAKI_CODEC_H265;
    info_.video_profile_auto_downgrade = true;
    info_.enable_dualsense = true;
    info_.enable_keyboard = false;
    info_.auto_regist = false;
    info_.packet_loss_max = 0.05;
    info_.enable_idr_on_fec_failure = true;
    // This queue holds compressed access units, not decoded frames. A bursty
    // link (or a GPU hitch in the decoder/presenter) can deliver several
    // frames before the decode thread gets a time slice; a two-frame queue
    // dropped the oldest unit on every burst and asked the console for a new
    // IDR. That turned a 40 ms hiccup into a one-second decoder reset.
    //
    // Size it by time, not by a stovepipe constant: ~300 ms of stream, with
    // more slack when the user already asked for a frame buffer. The decode
    // thread drains this in a few milliseconds per frame, so the extra depth
    // only helps during a burst and does not add steady-state latency.
    max_video_queue_ = EncodedQueueFrames(profile.fps, profile.frame_buffer > 0);
    encoded_pool_.Clear();
    encoded_pool_.SetLimit(max_video_queue_ + 2);
    measured_content_fps_.store(std::clamp(profile.fps, 24, 120));

    std::vector<uint8_t> account(8, 0);
    size_t account_size = account.size();
    if (!profile.psn_account_id.empty()) {
        chiaki_base64_decode(profile.psn_account_id.c_str(), profile.psn_account_id.size(),
                             account.data(), &account_size);
    }
    std::memcpy(info_.psn_account_id, account.data(), 8);

    std::string decoder_error;
    decoder_.SetBackend(static_cast<media::DecodeBackend>(
        std::clamp(profile.decoder, 0, 6)));
    decoder_.SetChromaQuality(std::clamp(profile.chroma, 0, 2));
    if (!decoder_.OpenStream(media::StreamCodec::Hevc, decoder_error)) {
        error = "decoder: " + decoder_error;
        return false;
    }

    if (chiaki_session_init(&session_, &info_, &log_) != CHIAKI_ERR_SUCCESS) {
        error = "session init failed";
        decoder_.Close();
        return false;
    }

    void* callback_user = callback_context_.get();
    chiaki_session_set_video_sample_cb(&session_, &Streaming::VideoCallback,
                                       callback_user);
    chiaki_session_set_event_cb(&session_, &Streaming::EventCallback,
                                callback_user);

    if (opus_ctx_) {
        ChiakiAudioSink sink{};
        sink.user = callback_user;
        sink.header_cb = &Streaming::AudioHeaderCallback;
        sink.frame_cb = &Streaming::AudioFrameCallback;
        chiaki_session_set_audio_sink(&session_, &sink);
    }

    // PS5 haptics arrive as their own 3 kHz audio stream. Without this sink the
    // frames are dropped and a DualSense never vibrates in PS5 games (classic
    // CHIAKI_EVENT_RUMBLE is a PS4-era path).
    {
        ChiakiAudioSink haptics{};
        haptics.user = callback_user;
        haptics.header_cb = nullptr;
        haptics.frame_cb = &Streaming::HapticsFrameCallback;
        chiaki_session_set_haptics_sink(&session_, &haptics);
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        message_ = "Connecting to " + profile.host;
    }
    state_.store(StreamState::Connecting);
    if (chiaki_session_start(&session_) != CHIAKI_ERR_SUCCESS) {
        error = "session start failed";
        state_.store(StreamState::Failed);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            message_ = "Session start failed";
        }
        chiaki_session_fini(&session_);
        decoder_.Close();
        return false;
    }

    BeginSessionTelemetry();
    initialised_ = true;
    started_ = std::chrono::steady_clock::now();
    stats_started_ = started_;
    frame_count_.store(0);
    audio_frames_.store(0);
    buffer_target_.store(1);
    ordered_target_.store(1);
    ordered_emergency_ = 0;
    ordered_mode_.store(false);
    buffer_drops_.store(0);
    duplicate_drops_total_.store(0);
    stats_duplicate_drops_.store(0);
    queue_pressure_seq_.store(0);
    queue_pressure_peak_.store(0);
    stats_unique_frames_.store(0);
    unique_drop_total_.store(0);
    unique_received_total_.store(0);
    unique_submitted_total_.store(0);
    unique_discarded_total_.store(0);
    unique_interval_us_.store(0);
    last_unique_decoded_ms_ = -1.0;
    primed_ = false;
    last_drought_ = -100.0;
    last_recovery_ = 0.0;
    last_drop_ = -100.0;
    last_ordered_drop_ = -100.0;
    last_ordered_recovery_ = 0.0;
    last_queue_ = 0;
    stats_frames_.store(0);
    stats_lost_.store(0);
    stats_decode_us_.store(0);
    stats_decode_count_.store(0);
    stats_decode_max_us_.store(0);
    stats_bytes_.store(0);
    stats_arrival_us_.store(0);
    stats_arrival_count_.store(0);
    stats_arrival_outliers_.store(0);
    stats_video_queue_drops_.store(0);
    video_queue_depth_.store(0);
    video_queue_peak_.store(0);
    idr_requests_.store(0);
    stats_idr_requests_.store(0);
    stats_stale_unique_drops_.store(0);
    stats_fresh_unique_drops_.store(0);
    stats_fec_failures_.store(0);
    stats_chiaki_idr_recoveries_.store(0);
    stats_recovered_frames_.store(0);
    decoded_queue_peak_.store(0);
    stats_max_dropped_age_us_.store(0);
    stats_encode_wait_us_.store(0);
    stats_encode_wait_count_.store(0);
    stats_encode_wait_max_us_.store(0);
    last_video_packet_ms_.store(0);
    last_decoded_output_ms_.store(0);
    last_idr_request_ms_.store(0);
    idr_interval_ms_.store(500);
    have_last_decoded_ = false;
    {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        frames_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(video_mutex_);
        video_run_ = true;
        video_queue_.clear();
        video_queue_drops_.store(0);
    }
    session_live_.store(state_.load() != StreamState::Failed);
    // Do not overwrite an early CHIAKI_EVENT_QUIT: a fast IN_USE response can
    // arrive before chiaki_session_start returns. The state was set to
    // Connecting before the start call, so a quit remains Failed.
    const bool failed_during_start = state_.load() == StreamState::Failed;
    if (!failed_during_start) {
        decode_thread_ = std::thread(&Streaming::DecodeThreadMain, this);
    }
    return true;
}

void Streaming::Stop() {
    session_live_.store(false);

    // Stop the decode thread first: it references decoder_ and may be in a
    // chiaki IDR request. Draining it before session teardown removes both
    // races.
    {
        std::lock_guard<std::mutex> lock(video_mutex_);
        video_run_ = false;
        dispositions_.teardown_encoded.fetch_add(
            static_cast<std::uint64_t>(video_queue_.size()),
            std::memory_order_relaxed);
        video_queue_.clear();
        encoded_pool_.Clear();
    }
    video_cv_.notify_all();
    if (decode_thread_.joinable()) {
        decode_thread_.join();
    }
    // No producer is active now. Clear a pending IDR request so it cannot
    // survive into the next session with a stale reason.
    ResetIdrState();
    // A stopped or failed session must not leave decoded frames for the next
    // Watch/Connect to consume. This is a diagnostic discard, not a drop.
    DiscardQueuedFrames(true);
    frame_cv_.notify_all();

    std::lock_guard<std::mutex> api(api_mutex_);
    if (initialised_) {
        // Tell the console "no buttons held" explicitly, and give the feedback
        // thread one send interval to deliver it before the sockets close.
        // Without this, disconnecting while holding a trigger can leave the
        // console acting on a stuck input until its own timeout.
        ChiakiControllerState idle;
        chiaki_controller_state_set_idle(&idle);
        chiaki_session_set_controller_state(&session_, &idle);
        std::this_thread::sleep_for(std::chrono::milliseconds(24));

        // A polite FIN leaves the pairing's session reserved on the console
        // for 1-2 minutes, and reconnects during that window are refused.
        // Setting SO_LINGER(0) turns the control-socket close into a RST,
        // which frees the session immediately (verified behaviour, see
        // docs/09-session.md).
        if (!CHIAKI_SOCKET_IS_INVALID(session_.ctrl.sock)) {
            linger reset{};
            reset.l_onoff = 1;
            reset.l_linger = 0;
            ::setsockopt(session_.ctrl.sock, SOL_SOCKET, SO_LINGER,
                         reinterpret_cast<const char*>(&reset), sizeof(reset));
        }

        chiaki_session_stop(&session_);
        chiaki_session_join(&session_);
        chiaki_session_fini(&session_);
        initialised_ = false;
    }
    // No chiaki callback can be in flight after the join. The token is released
    // only after that point so a late callback cannot dereference freed memory.
    callback_context_.reset();
    decoder_.Close();

    if (swr_) {
        swr_free(reinterpret_cast<SwrContext**>(&swr_));
    }
    if (opus_frame_) {
        av_frame_free(reinterpret_cast<AVFrame**>(&opus_frame_));
    }
    if (opus_ctx_) {
        avcodec_free_context(reinterpret_cast<AVCodecContext**>(&opus_ctx_));
    }

    state_.store(StreamState::Idle);

    {
        std::lock_guard<std::mutex> lock(feedback_mutex_);
        feedback_ = PadConsoleFeedback{};
        trigger_nibble_ = 0;
        haptic_nibble_ = 0;
        feedback_version_.store(0);
    }
    {
        std::lock_guard<std::mutex> lock(haptics_mutex_);
        haptics_left_ = 0;
        haptics_right_ = 0;
        haptics_seq_.store(0);
        haptics_seen_ = 0;
    }
    chiaki_controller_state_set_idle(&controller_state_);
    chiaki_orientation_tracker_init(&tracker_);
    chiaki_accel_new_zero_set_inactive(&accel_zero_, false);
    touch_ids_[0] = touch_ids_[1] = 0xFF;
    touch_active_[0] = touch_active_[1] = false;

    std::lock_guard<std::mutex> lock(mutex_);
    message_.clear();
}

bool Streaming::VideoCallback(uint8_t* buf, size_t size, int32_t frames_lost, bool recovered,
                              void* user) {
    auto* context = static_cast<CallbackContext*>(user);
    if (!context || !context->owner ||
        context->generation !=
            context->owner->callback_generation_.load(std::memory_order_acquire)) {
        return true;
    }
    if (recovered) {
        context->owner->stats_recovered_frames_.fetch_add(
            1, std::memory_order_relaxed);
    }
    context->owner->OnVideo(buf, size, frames_lost, recovered);
    return true;
}

void Streaming::OnChiakiLog(const char* message) {
    if (!message) {
        return;
    }
    // Preserve the historical diagnostic counters keyed off libchiaki logs;
    // the structured VIDEO_FEC_FAILURE event is logged separately and does not
    // double-count them. The per-frame recovery flag is authoritative for AI
    // history resets.
    if (std::strstr(message, "FEC failed")) {
        stats_fec_failures_.fetch_add(1, std::memory_order_relaxed);
    }
    if (std::strstr(message, "waiting for IDR")) {
        stats_chiaki_idr_recoveries_.fetch_add(1, std::memory_order_relaxed);
    }
}

void Streaming::OnVideo(uint8_t* buf, size_t size, int32_t frames_lost,
                        bool recovered) {
    stats_lost_.fetch_add(frames_lost > 0 ? frames_lost : 0);
    stats_bytes_.fetch_add(static_cast<long long>(size));
    if (!buf || size == 0) {
        return;
    }

    // Keep this callback short: it runs on chiaki's RTP receive thread. The
    // decode (hw transfer + swscale) happens on DecodeThreadMain.
    last_video_packet_ms_.store(::GetTickCount64(), std::memory_order_relaxed);
    bool overflow = false;
    {
        std::lock_guard<std::mutex> lock(video_mutex_);
        if (!video_run_) {
            return;
        }
        // Bound memory, not latency: this queue is compressed data and the
        // decode thread drains it at ~2.4 ms/frame. Dropping a unit is a last
        // resort for a genuinely stuck producer. Dropping compressed data
        // breaks the reference chain, so the IDR request is raised as a flag
        // and sent from the decode thread, never while holding this lock: the
        // RTP thread must get back to recvfrom immediately.
        if (video_queue_.size() >= max_video_queue_) {
            encoded_pool_.Give(std::move(video_queue_.front().bytes));
            video_queue_.pop_front();
            video_queue_drops_.fetch_add(1);
            stats_video_queue_drops_.fetch_add(1);
            overflow = true;
        }
        EncodedUnit unit;
        unit.bytes = encoded_pool_.Take();
        unit.bytes.assign(buf, buf + size);
        unit.enqueued_at = std::chrono::steady_clock::now();
        unit.frames_lost = frames_lost > 0 ? frames_lost : 0;
        unit.recovered = recovered;
        video_queue_.push_back(std::move(unit));
        const int depth = static_cast<int>(video_queue_.size());
        video_queue_depth_.store(depth, std::memory_order_relaxed);
        int peak = video_queue_peak_.load(std::memory_order_relaxed);
        while (depth > peak &&
               !video_queue_peak_.compare_exchange_weak(peak, depth,
                                                        std::memory_order_relaxed)) {
        }
    }
    if (overflow) {
        QueueIdrRequest(brp::diag::FrameReason::QueueOverflow);
    }
    video_cv_.notify_one();
}

void Streaming::DecodeThreadMain() {
    // Keep the producer one step ahead of presentation. MMCSS + HIGHEST keeps
    // the decode thread scheduled even when the shell, browser or a background
    // task is busy; it is the thread that turns network packets into frames.
    DWORD mmcss_index = 0;
    HANDLE mmcss = ::AvSetMmThreadCharacteristicsW(L"Games", &mmcss_index);
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    // IDR requests are network traffic and can block. They are raised by the
    // RTP thread (queue overflow) or by the watchdog below, but sent here
    // through the single counted RequestIdr path.

    for (;;) {
        EncodedUnit unit;
        {
            std::unique_lock<std::mutex> lock(video_mutex_);
            video_cv_.wait(lock, [this] { return !video_run_ || !video_queue_.empty(); });
            if (!video_run_ && video_queue_.empty()) {
                return;
            }
            unit = std::move(video_queue_.front());
            video_queue_.pop_front();
            video_queue_depth_.store(static_cast<int>(video_queue_.size()),
                                     std::memory_order_relaxed);
        }
        const std::uint64_t dequeue_ms = ::GetTickCount64();
        if (unit.enqueued_at.time_since_epoch().count() != 0) {
            const double wait_ms =
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - unit.enqueued_at)
                    .count();
            // Ignore session-start/keyframe pathology; a real queue stall is
            // reported by the stream stats and the stall classification.
            if (wait_ms >= 0.0 && wait_ms < 5000.0) {
                const long long wait_us =
                    static_cast<long long>(std::llround(wait_ms * 1000.0));
                stats_encode_wait_us_.fetch_add(wait_us);
                stats_encode_wait_count_.fetch_add(1);
                long long previous = stats_encode_wait_max_us_.load();
                while (wait_us > previous &&
                       !stats_encode_wait_max_us_.compare_exchange_weak(previous,
                                                                         wait_us)) {
                }
            }
        }
        ServiceIdr(dequeue_ms);

        const auto decode_start = std::chrono::steady_clock::now();
        const std::uint64_t qpc_decode_start = brp::diag::QpcNow();
        const bool fed = decoder_.Feed(unit.bytes.data(), unit.bytes.size());
        {
            std::lock_guard<std::mutex> lock(video_mutex_);
            encoded_pool_.Give(std::move(unit.bytes));
        }
        if (!fed) {
            // Backoff may reject this attempt. Keep the request pending with
            // its original reason so the next ServiceIdr tick sends it through
            // the common counted path instead of losing it.
            decoder_.clear_keyframe_request();
            QueueIdrRequest(brp::diag::FrameReason::FeedFailure);
            ServiceIdr(::GetTickCount64());
            continue;
        }

        media::DecodedFrame frame;
        int decoded = 0;
        int unique = 0;
        bool unit_metadata_attached = false;
        while (decoder_.Receive(frame)) {
            if (!unit_metadata_attached) {
                frame.frames_lost = unit.frames_lost;
                frame.recovered = unit.recovered;
                frame.discontinuity = unit.frames_lost > 0 || unit.recovered;
                unit_metadata_attached = true;
            }
            static int last_trc = -2;
            static int last_primaries = -2;
            static int last_space = -2;
            static int last_depth = -1;
            if (frame.color_trc != last_trc ||
                frame.color_primaries != last_primaries ||
                frame.colorspace != last_space || frame.bit_depth != last_depth) {
                last_trc = frame.color_trc;
                last_primaries = frame.color_primaries;
                last_space = frame.colorspace;
                last_depth = frame.bit_depth;
                std::fprintf(stderr,
                             "[decode] color: depth=%d trc=%d primaries=%d "
                             "space=%d range=%d pq=%d hdr_unknown=%d\n",
                             frame.bit_depth, frame.color_trc,
                             frame.color_primaries, frame.colorspace,
                             frame.color_range, frame.pq ? 1 : 0,
                             frame.hdr_unknown ? 1 : 0);
            }
            const auto arrived = std::chrono::steady_clock::now();
            if (have_last_decoded_) {
                const double dt_ms = std::chrono::duration<double, std::milli>(
                                         arrived - last_decoded_at_)
                                         .count();
                // Ignore pathological gaps (session start, keyframe wait);
                // they are counted as lost/recovery elsewhere.
                if (dt_ms > 4.0 && dt_ms < 50.0) {
                    stats_arrival_us_.fetch_add(
                        static_cast<long long>(std::llround(dt_ms * 1000.0)));
                    stats_arrival_count_.fetch_add(1);
                    if (dt_ms < 13.5 || dt_ms > 20.0) {
                        stats_arrival_outliers_.fetch_add(1);
                    }
                }
            }
            last_decoded_at_ = arrived;
            have_last_decoded_ = true;
            frame.session_id = session_epoch_.load(std::memory_order_relaxed);
            frame.id = NextSourceId();
            frame.decoded_ms =
                std::chrono::duration<double, std::milli>(arrived.time_since_epoch()).count();
            frame.qpc_decode_start = qpc_decode_start;
            frame.source_ms =
                unit.enqueued_at.time_since_epoch().count() != 0
                    ? std::chrono::duration<double, std::milli>(
                          unit.enqueued_at.time_since_epoch())
                          .count()
                    : frame.decoded_ms;

            if (!frame.duplicate) {
                ++unique;
                if (last_unique_decoded_ms_ > 0.0 &&
                    frame.decoded_ms > last_unique_decoded_ms_) {
                    const double interval_ms =
                        frame.decoded_ms - last_unique_decoded_ms_;
                    if (interval_ms >= 6.0 && interval_ms <= 50.0) {
                        unique_interval_us_.store(
                            std::llround(interval_ms * 1000.0),
                            std::memory_order_relaxed);
                    } else if (interval_ms > 50.0) {
                        // Pause or timestamp discontinuity: tell the pacer not
                        // to carry the previous burst into the resumed stream.
                        unique_interval_us_.store(0, std::memory_order_relaxed);
                    }
                }
                last_unique_decoded_ms_ = frame.decoded_ms;
            }
            {
                std::lock_guard<std::mutex> lock(frame_mutex_);
                frame.qpc_enqueued = brp::diag::QpcNow();
                frames_.push_back(std::move(frame));
                dispositions_.queued.fetch_add(1, std::memory_order_relaxed);
                TraceFrame(decode_trace_, frames_.back(),
                           brp::diag::FrameStage::Queue,
                           brp::diag::FrameDisposition::Queued,
                           brp::diag::FrameReason::None,
                           static_cast<std::uint32_t>(frames_.size()));
                // 8 is the hard decoded-queue capacity. Measure after the trim:
                // the previous code recorded the ninth push before dropping it,
                // which read like a 9-frame buffer when the real cap is 8.
                while (frames_.size() > 8) {
                    const media::DecodedFrame& dropped = frames_.front();
                    if (dropped.duplicate || dropped.near_duplicate) {
                        const bool near_only =
                            !dropped.duplicate && dropped.near_duplicate;
                        NoteDuplicateDrop(1, near_only);
                        TraceFrame(decode_trace_, dropped,
                                   brp::diag::FrameStage::Queue,
                                   near_only
                                       ? brp::diag::FrameDisposition::
                                             NearDuplicateTrimmed
                                       : brp::diag::FrameDisposition::
                                             DuplicateTrimmed,
                                   brp::diag::FrameReason::DecoderOverflow,
                                   static_cast<std::uint32_t>(frames_.size()));
                    } else {
                        const bool fresh = NoteUniqueDrop(dropped);
                        buffer_drops_.fetch_add(1);
                        unique_drop_total_.fetch_add(1);
                        TraceFrame(
                            decode_trace_, dropped,
                            brp::diag::FrameStage::Queue,
                            fresh
                                ? brp::diag::FrameDisposition::FreshUniqueDropped
                                : brp::diag::FrameDisposition::StaleUniqueDropped,
                            brp::diag::FrameReason::DecoderOverflow,
                            static_cast<std::uint32_t>(frames_.size()));
                    }
                    frames_.pop_front();
                }
                const int depth = static_cast<int>(frames_.size());
                int peak = decoded_queue_peak_.load(std::memory_order_relaxed);
                while (depth > peak &&
                       !decoded_queue_peak_.compare_exchange_weak(
                           peak, depth, std::memory_order_relaxed)) {
                }
            }
            frame_cv_.notify_one();
            // Input probe: the first decoded frame after a controller change
            // closes the console + encode + network + decode loop.
            const long long change_us = input_change_us_.exchange(-1);
            if (change_us >= 0) {
                const long long now_us =
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
                const long long delta = now_us - change_us;
                if (delta > 0 && delta < 2000000) {
                    input_response_last_us_.store(delta);
                    input_response_sum_us_.fetch_add(delta);
                    input_response_count_.fetch_add(1);
                }
            }
            ++decoded;
        }

        // Decoder receive/send failures set need_keyframe_. Funnel that into
        // the same counted IDR path as a feed failure instead of leaving the
        // request latched and invisible.
        if (decoder_.need_keyframe()) {
            decoder_.clear_keyframe_request();
            QueueIdrRequest(brp::diag::FrameReason::FeedFailure);
        }

        const std::uint64_t decoded_now = ::GetTickCount64();
        if (decoded > 0) {
            last_decoded_output_ms_.store(decoded_now, std::memory_order_relaxed);
        } else {
            const std::uint64_t last_decoded =
                last_decoded_output_ms_.load(std::memory_order_relaxed);
            if (last_decoded != 0 && session_live_.load()) {
                // Packets are arriving but the decoder has produced nothing for
                // a while: usually a broken reference after a dropped unit or a
                // lost FEC block. Ask for a fresh IDR instead of waiting for the
                // console to notice, but never storm it during a genuine
                // network outage (no packets at all) and never more than once
                // per 1.5 s.
                const std::uint64_t last_packet =
                    last_video_packet_ms_.load(std::memory_order_relaxed);
                const std::uint64_t last_idr =
                    last_idr_request_ms_.load(std::memory_order_relaxed);
                if (decoded_now - last_decoded > 400 && last_packet != 0 &&
                    decoded_now - last_packet < 250 &&
                    decoded_now - last_idr > 1500) {
                    QueueIdrRequest(brp::diag::FrameReason::Watchdog);
                }
            }
        }
        ServiceIdr(::GetTickCount64());

        const long long decode_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::steady_clock::now() - decode_start)
                                        .count();
        stats_decode_us_.fetch_add(decode_us);
        stats_decode_count_.fetch_add(1);
        long long previous_max = stats_decode_max_us_.load();
        while (decode_us > previous_max &&
               !stats_decode_max_us_.compare_exchange_weak(previous_max, decode_us)) {
        }
        if (decoded > 0) {
            frame_count_.fetch_add(decoded);
            stats_frames_.fetch_add(decoded);
            stats_unique_frames_.fetch_add(unique);
            unique_received_total_.fetch_add(static_cast<std::uint64_t>(unique));
            TryEnterStreaming();
        }
    }
    if (mmcss) {
        ::AvRevertMmThreadCharacteristics(mmcss);
    }
}

void Streaming::EventCallback(ChiakiEvent* event, void* user) {
    auto* context = static_cast<CallbackContext*>(user);
    if (!context || !context->owner ||
        context->generation !=
            context->owner->callback_generation_.load(std::memory_order_acquire)) {
        return;
    }
    // An event arriving after Stop() completed must not revive an idle object.
    // Early events during Start() are still delivered while state is Connecting.
    if (!context->owner->session_live_.load(std::memory_order_acquire) &&
        context->owner->state_.load(std::memory_order_acquire) ==
            StreamState::Idle) {
        return;
    }
    context->owner->OnEvent(event);
}

void Streaming::OnEvent(ChiakiEvent* event) {
    if (!event) {
        return;
    }
    static const bool probe = std::getenv("BRP_PAD_PROBE") != nullptr;
    switch (event->type) {
        case CHIAKI_EVENT_CONNECTED: {
            std::lock_guard<std::mutex> lock(mutex_);
            message_ = "Connected, waiting for video";
            break;
        }
        case CHIAKI_EVENT_QUIT: {
            state_.store(StreamState::Failed);
            std::lock_guard<std::mutex> lock(mutex_);
            message_ = std::string("Session ended: ") + chiaki_quit_reason_string(event->quit.reason);
            break;
        }
        case CHIAKI_EVENT_RUMBLE: {
            std::lock_guard<std::mutex> lock(feedback_mutex_);
            feedback_.rumble = true;
            feedback_.strong = event->rumble.left;
            feedback_.weak = event->rumble.right;
            feedback_.version = feedback_version_.fetch_add(1) + 1;
            if (probe) {
                std::fprintf(stderr, "[pad] rumble left=%u right=%u\n", feedback_.strong,
                             feedback_.weak);
            }
            break;
        }
        case CHIAKI_EVENT_TRIGGER_EFFECTS: {
            std::lock_guard<std::mutex> lock(feedback_mutex_);
            feedback_.triggers = true;
            feedback_.left.bytes[0] = event->trigger_effects.type_left;
            std::memcpy(&feedback_.left.bytes[1], event->trigger_effects.left, 10);
            feedback_.right.bytes[0] = event->trigger_effects.type_right;
            std::memcpy(&feedback_.right.bytes[1], event->trigger_effects.right, 10);
            feedback_.version = feedback_version_.fetch_add(1) + 1;
            if (probe) {
                std::fprintf(stderr,
                             "[pad] trigger effects L=%02x [%02x %02x %02x %02x] R=%02x [%02x %02x "
                             "%02x %02x]\n",
                             feedback_.left.bytes[0], feedback_.left.bytes[1],
                             feedback_.left.bytes[2], feedback_.left.bytes[3],
                             feedback_.left.bytes[4], feedback_.right.bytes[0],
                             feedback_.right.bytes[1], feedback_.right.bytes[2],
                             feedback_.right.bytes[3], feedback_.right.bytes[4]);
            }
            break;
        }
        case CHIAKI_EVENT_LED_COLOR: {
            std::lock_guard<std::mutex> lock(feedback_mutex_);
            feedback_.led = true;
            feedback_.r = event->led_state[0];
            feedback_.g = event->led_state[1];
            feedback_.b = event->led_state[2];
            feedback_.version = feedback_version_.fetch_add(1) + 1;
            if (probe) {
                std::fprintf(stderr, "[pad] led %u %u %u\n", feedback_.r, feedback_.g,
                             feedback_.b);
            }
            break;
        }
        case CHIAKI_EVENT_PLAYER_INDEX: {
            static const uint8_t kMasks[5] = {0x04, 0x0A, 0x15, 0x1B, 0x1F};
            const uint8_t index = event->player_index < 5 ? event->player_index : 4;
            std::lock_guard<std::mutex> lock(feedback_mutex_);
            feedback_.player_leds = true;
            feedback_.player_mask = kMasks[index];
            feedback_.version = feedback_version_.fetch_add(1) + 1;
            if (probe) {
                std::fprintf(stderr, "[pad] player index %u\n", index);
            }
            break;
        }
        case CHIAKI_EVENT_HAPTIC_INTENSITY: {
            std::lock_guard<std::mutex> lock(feedback_mutex_);
            switch (event->intensity) {
                case Off: haptic_nibble_ = 0x0F; break;
                case Weak: haptic_nibble_ = 0x03; break;
                case Medium: haptic_nibble_ = 0x02; break;
                default: haptic_nibble_ = 0x00; break;
            }
            feedback_.intensity = static_cast<uint8_t>((trigger_nibble_ << 4) | haptic_nibble_);
            feedback_.version = feedback_version_.fetch_add(1) + 1;
            break;
        }
        case CHIAKI_EVENT_TRIGGER_INTENSITY: {
            std::lock_guard<std::mutex> lock(feedback_mutex_);
            switch (event->intensity) {
                case Off: trigger_nibble_ = 0x0F; break;
                case Weak: trigger_nibble_ = 0x09; break;
                case Medium: trigger_nibble_ = 0x06; break;
                default: trigger_nibble_ = 0x00; break;
            }
            feedback_.intensity = static_cast<uint8_t>((trigger_nibble_ << 4) | haptic_nibble_);
            feedback_.version = feedback_version_.fetch_add(1) + 1;
            break;
        }
        case CHIAKI_EVENT_MOTION_RESET: {            chiaki_accel_new_zero_set_active(&accel_zero_, tracker_.accel_x, tracker_.accel_y,
                                             tracker_.accel_z, false);
            break;
        }
        case CHIAKI_EVENT_VIDEO_FEC_FAILURE: {
            // Structured diagnostic: carries the wire frame index and whether
            // chiaki requested an IDR. Counter semantics stay with the legacy
            // log matcher so existing stream diagnostics do not double-count.
            static std::atomic<std::uint64_t> last_log_ms{0};
            const std::uint64_t now_ms = ::GetTickCount64();
            std::uint64_t previous = last_log_ms.load(std::memory_order_relaxed);
            if (now_ms - previous >= 1000 &&
                last_log_ms.compare_exchange_strong(previous, now_ms,
                                                    std::memory_order_relaxed)) {
                std::fprintf(stderr,
                             "[stream] video FEC failure frame=%d idr_requested=%d\n",
                             event->video_fec_failure.frame_index,
                             event->video_fec_failure.idr_request_sent ? 1 : 0);
            }
            break;
        }
        default:
            break;
    }
}

PadConsoleFeedback Streaming::feedback() const {
    std::lock_guard<std::mutex> lock(feedback_mutex_);
    return feedback_;
}

void Streaming::AudioHeaderCallback(ChiakiAudioHeader* header, void* user) {
    auto* context = static_cast<CallbackContext*>(user);
    if (!header || !context || !context->owner ||
        context->generation !=
            context->owner->callback_generation_.load(std::memory_order_acquire)) {
        return;
    }
    std::fprintf(stderr, "[stream] audio header: %u ch, %u Hz\n",
                 static_cast<unsigned>(header->channels),
                 static_cast<unsigned>(header->rate));
}

void Streaming::AudioFrameCallback(uint8_t* buf, size_t size, void* user) {
    auto* context = static_cast<CallbackContext*>(user);
    if (!context || !context->owner ||
        context->generation !=
            context->owner->callback_generation_.load(std::memory_order_acquire)) {
        return;
    }
    context->owner->OnAudio(buf, size);
}

void Streaming::HapticsFrameCallback(uint8_t* buf, size_t size, void* user) {
    auto* context = static_cast<CallbackContext*>(user);
    if (!context || !context->owner ||
        context->generation !=
            context->owner->callback_generation_.load(std::memory_order_acquire)) {
        return;
    }
    context->owner->OnHaptics(buf, size);
}

void Streaming::OnHaptics(uint8_t* buf, size_t size) {
    // Stereo int16 at 3 kHz; a frame is about 10 ms. The average |sample| per
    // channel is what chiaki-ng feeds to rumble when full haptics are not
    // available (Bluetooth, or a non-DualSense pad).
    if (!buf || size == 0 || (size % (2 * sizeof(int16_t))) != 0) {
        return;
    }
    const size_t count = size / (2 * sizeof(int16_t));
    uint64_t sum_left = 0;
    uint64_t sum_right = 0;
    for (size_t i = 0; i < count; ++i) {
        int16_t left = 0;
        int16_t right = 0;
        std::memcpy(&left, buf + i * 4, sizeof(int16_t));
        std::memcpy(&right, buf + i * 4 + 2, sizeof(int16_t));
        sum_left += static_cast<uint64_t>(left < 0 ? -left : left) * 2;
        sum_right += static_cast<uint64_t>(right < 0 ? -right : right) * 2;
    }
    uint16_t left = static_cast<uint16_t>(std::min<uint64_t>(sum_left / count, 0xFFFF));
    uint16_t right = static_cast<uint16_t>(std::min<uint64_t>(sum_right / count, 0xFFFF));
    {
        std::lock_guard<std::mutex> lock(haptics_mutex_);
        haptics_left_ = left;
        haptics_right_ = right;
        haptics_seq_.fetch_add(1);
    }
    static const bool probe = std::getenv("BRP_PAD_PROBE") != nullptr;
    if (probe) {
        static uint64_t frames = 0;
        static uint64_t last_report = 0;
        static uint16_t peak_l = 0;
        static uint16_t peak_r = 0;
        ++frames;
        peak_l = std::max(peak_l, left);
        peak_r = std::max(peak_r, right);
        const uint64_t now = chiaki_time_now_monotonic_ms();
        if (now - last_report >= 1000) {
            std::fprintf(stderr, "[pad] haptics %llu frames/s  peak L=%u R=%u\n",
                         static_cast<unsigned long long>(frames), peak_l, peak_r);
            frames = 0;
            peak_l = 0;
            peak_r = 0;
            last_report = now;
        }
    }
}

bool Streaming::TakeHaptics(uint16_t& left, uint16_t& right) {
    const uint32_t seq = haptics_seq_.load();
    if (seq == haptics_seen_) {
        return false;
    }
    haptics_seen_ = seq;
    std::lock_guard<std::mutex> lock(haptics_mutex_);
    left = haptics_left_;
    right = haptics_right_;
    return true;
}

void Streaming::OnAudio(uint8_t* buf, size_t size) {
    audio::Engine* engine = audio_.load();
    if (!opus_ctx_ || !engine || size == 0) {
        return;
    }

    AVPacket* packet = av_packet_alloc();
    if (!packet) {
        return;
    }
    if (av_new_packet(packet, static_cast<int>(size)) < 0) {
        av_packet_free(&packet);
        return;
    }
    std::memcpy(packet->data, buf, size);

    const int sent = avcodec_send_packet(static_cast<AVCodecContext*>(opus_ctx_), packet);
    av_packet_free(&packet);
    if (sent < 0) {
        return;
    }

    auto* frame = static_cast<AVFrame*>(opus_frame_);
    while (avcodec_receive_frame(static_cast<AVCodecContext*>(opus_ctx_), frame) == 0) {
        // Opus is always 48 kHz stereo, so the resampler is a one-time setup:
        // rebuilding and reinitialising it for every 10 ms packet was pure
        // churn on chiaki's audio thread.
        auto** swr = reinterpret_cast<SwrContext**>(&swr_);
        if (!swr_) {
            AVChannelLayout out_layout{};
            av_channel_layout_default(&out_layout, 2);
            SwrContext* created = nullptr;
            if (swr_alloc_set_opts2(&created, &out_layout, AV_SAMPLE_FMT_FLT, 48000,
                                    &frame->ch_layout,
                                    static_cast<AVSampleFormat>(frame->format),
                                    frame->sample_rate, 0, nullptr) >= 0 &&
                swr_init(created) >= 0) {
                swr_ = created;
            } else if (created) {
                swr_free(&created);
            }
            av_channel_layout_uninit(&out_layout);
        }

        if (swr_) {
            const int max_out = swr_get_out_samples(*swr, frame->nb_samples);
            if (max_out > 0) {
                pcm_scratch_.resize(static_cast<size_t>(max_out) * 2);
                uint8_t* dst[1] = {reinterpret_cast<uint8_t*>(pcm_scratch_.data())};
                const int converted =
                    swr_convert(*swr, dst, max_out,
                                const_cast<const uint8_t**>(frame->extended_data),
                                frame->nb_samples);
                if (converted > 0) {
                    engine->Push(pcm_scratch_.data(), converted);
                    audio_frames_.fetch_add(converted);
                }
            }
        }
        av_frame_unref(frame);
    }
}

std::string Streaming::message() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return message_;
}

bool Streaming::TryEnterStreaming() {
    if (!session_live_.load(std::memory_order_acquire)) {
        return false;
    }
    StreamState expected = StreamState::Connecting;
    if (!state_.compare_exchange_strong(expected, StreamState::Streaming,
                                        std::memory_order_acq_rel,
                                        std::memory_order_acquire)) {
        // Failed/Idle must never be overwritten by decode work that was already
        // queued when the session ended.
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    message_ = "Streaming 1080p60";
    return true;
}

std::uint64_t Streaming::LastVideoPacketAgeMs() const {
    const std::uint64_t last =
        last_video_packet_ms_.load(std::memory_order_relaxed);
    if (last == 0) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    const std::uint64_t now = ::GetTickCount64();
    return now >= last ? now - last : 0;
}

bool Streaming::RequestRecoveryIdr(brp::diag::FrameReason reason) {
    return RequestIdr(::GetTickCount64(), reason);
}

bool Streaming::WaitForFrame(int timeout_ms) {
    std::unique_lock<std::mutex> lock(frame_mutex_);
    if (!frames_.empty()) {
        return true;
    }
    return frame_cv_.wait_for(lock, std::chrono::milliseconds(std::max(1, timeout_ms)),
                              [this]() { return !frames_.empty(); });
}
int Streaming::queue_depth() {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    return static_cast<int>(frames_.size());
}

bool Streaming::TakeNewestFrame(media::DecodedFrame& out) {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    if (frames_.empty()) {
        last_queue_ = 0;
        return false;
    }
    const int entry_depth = static_cast<int>(frames_.size());
    if (frames_.size() > 1) {
        const size_t dropped = frames_.size() - 1;
        int unique = 0;
        int exact_duplicates = 0;
        int near_duplicates = 0;
        for (size_t i = 0; i < dropped; ++i) {
            const auto& frame = frames_[i];
            if (frame.duplicate || frame.near_duplicate) {
                const bool near_only = !frame.duplicate && frame.near_duplicate;
                if (near_only) {
                    ++near_duplicates;
                } else {
                    ++exact_duplicates;
                }
                TraceFrame(take_trace_, frame, brp::diag::FrameStage::Take,
                           near_only
                               ? brp::diag::FrameDisposition::NearDuplicateTrimmed
                               : brp::diag::FrameDisposition::DuplicateTrimmed,
                           brp::diag::FrameReason::QueueCapacity,
                           static_cast<std::uint32_t>(frames_.size()),
                           static_cast<std::uint32_t>(entry_depth));
            } else {
                const bool fresh = NoteUniqueDrop(frame);
                ++unique;
                TraceFrame(take_trace_, frame, brp::diag::FrameStage::Take,
                           fresh
                               ? brp::diag::FrameDisposition::FreshUniqueDropped
                               : brp::diag::FrameDisposition::StaleUniqueDropped,
                           brp::diag::FrameReason::QueueCapacity,
                           static_cast<std::uint32_t>(frames_.size()),
                           static_cast<std::uint32_t>(entry_depth));
            }
        }
        frames_.erase(frames_.begin(), frames_.begin() + dropped);
        buffer_drops_.fetch_add(unique);
        if (exact_duplicates > 0) {
            NoteDuplicateDrop(exact_duplicates, false);
        }
        if (near_duplicates > 0) {
            NoteDuplicateDrop(near_duplicates, true);
        }
        unique_drop_total_.fetch_add(static_cast<uint64_t>(unique));
        primed_ = false;
    }
    out = std::move(frames_.front());
    frames_.pop_front();
    dispositions_.submitted.fetch_add(1, std::memory_order_relaxed);
    TraceFrame(take_trace_, out, brp::diag::FrameStage::Take,
               brp::diag::FrameDisposition::Submitted,
               brp::diag::FrameReason::None,
               static_cast<std::uint32_t>(frames_.size()),
               static_cast<std::uint32_t>(entry_depth));
    if (!out.duplicate) {
        unique_submitted_total_.fetch_add(1);
    }
    last_queue_ = static_cast<int>(frames_.size());
    return true;
}

void Streaming::NoteLoss() {
    const auto now = std::chrono::steady_clock::now();
    const double seconds =
        std::chrono::duration<double>(now - started_).count();
    // Lost packets are the air link's fault, not a slow producer. A deeper
    // queue gives RUDP retransmits time to land instead of presenting a gap.
    buffer_target_.store(std::min(3, std::max(1, buffer_target_.load()) + 1));
    ordered_target_.store(std::min(3, ordered_target_.load() + 1));
    // These fields are also read/written by TakeFrame/TakeFrameOrdered under
    // frame_mutex_. StreamingService::Poll calls NoteLoss from another thread.
    std::lock_guard<std::mutex> lock(frame_mutex_);
    last_drop_ = seconds;
    last_ordered_drop_ = seconds;
    last_recovery_ = seconds;
    last_ordered_recovery_ = seconds;
}

bool Streaming::RequestIdr(std::uint64_t now_ms,
                           brp::diag::FrameReason reason) {
    // The decode watchdog and the transport watchdog can request in the same
    // session. Keep the rate gate and backoff state under the existing IDR
    // mutex, but release it before calling the sink: a test/UI sink may enqueue
    // another request and must not deadlock against this one.
    {
        std::lock_guard<std::mutex> lock(idr_mutex_);
        const std::uint64_t last_idr =
            last_idr_request_ms_.load(std::memory_order_relaxed);
        const std::uint32_t interval =
            idr_interval_ms_.load(std::memory_order_relaxed);
        if (now_ms - last_idr < interval) {
            return false;
        }
        // Back off while the console has not produced a frame since the last
        // request. A broken reference sometimes takes a moment to repair;
        // asking every 500 ms only floods the RTP path with IDR traffic.
        if (last_idr != 0 &&
            last_decoded_output_ms_.load(std::memory_order_relaxed) <= last_idr) {
            idr_interval_ms_.store(
                std::min<std::uint32_t>(4000, interval * 2),
                std::memory_order_relaxed);
        } else {
            idr_interval_ms_.store(500, std::memory_order_relaxed);
        }
        last_idr_request_ms_.store(now_ms, std::memory_order_relaxed);
        if (!session_live_.load(std::memory_order_relaxed)) {
            return false;
        }
        switch (reason) {
            case brp::diag::FrameReason::FeedFailure:
                stats_idr_feed_failed_.fetch_add(1, std::memory_order_relaxed);
                break;
            case brp::diag::FrameReason::Watchdog:
                stats_idr_watchdog_.fetch_add(1, std::memory_order_relaxed);
                break;
            case brp::diag::FrameReason::QueueOverflow:
                stats_idr_queue_overflow_.fetch_add(1, std::memory_order_relaxed);
                break;
            default:
                break;
        }
    }
    if (idr_sink_) {
        idr_sink_();
    } else {
        chiaki_session_request_idr(&session_);
    }
    idr_requests_.fetch_add(1);
    stats_idr_requests_.fetch_add(1);
    return true;
}

void Streaming::ResetIdrState() {
    std::lock_guard<std::mutex> lock(idr_mutex_);
    ++idr_generation_;
    // Do not clear idr_servicing_ here. If a request is still in flight, its
    // completion path must be the one that releases the in-flight slot; this
    // prevents a reset from allowing a second concurrent request.
    idr_pending_.store(false, std::memory_order_relaxed);
    idr_pending_reason_.store(
        static_cast<int>(brp::diag::FrameReason::None),
        std::memory_order_relaxed);
}

void Streaming::QueueIdrRequest(brp::diag::FrameReason reason) {
    std::lock_guard<std::mutex> lock(idr_mutex_);
    // First pending reason wins. A request that arrives while another one is
    // being serviced is queued only when the pending slot is empty; it will be
    // sent on the next tick, never lost by the service clear path.
    if (idr_pending_.load(std::memory_order_relaxed)) {
        return;
    }
    idr_pending_reason_.store(static_cast<int>(reason),
                              std::memory_order_relaxed);
    idr_pending_.store(true, std::memory_order_relaxed);
}

void Streaming::ServiceIdr(std::uint64_t now_ms) {
    brp::diag::FrameReason reason = brp::diag::FrameReason::None;
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(idr_mutex_);
        if (idr_servicing_ ||
            !idr_pending_.load(std::memory_order_relaxed)) {
            return;
        }
        reason = static_cast<brp::diag::FrameReason>(
            idr_pending_reason_.load(std::memory_order_relaxed));
        idr_pending_.store(false, std::memory_order_relaxed);
        idr_pending_reason_.store(
            static_cast<int>(brp::diag::FrameReason::None),
            std::memory_order_relaxed);
        idr_servicing_ = true;
        generation = idr_generation_;
    }

    const bool sent = RequestIdr(now_ms, reason);

    {
        std::lock_guard<std::mutex> lock(idr_mutex_);
        idr_servicing_ = false;
        if (generation != idr_generation_) {
            // A lifecycle reset happened while the request was in flight. Do
            // not resurrect the old pending state; a request queued after the
            // reset (if any) is already in the pending slot.
            return;
        }
        if (!sent) {
            if (session_live_.load(std::memory_order_relaxed)) {
                // Backoff: preserve the original reason as first pending. A
                // duplicate queued during service is superseded by it.
                idr_pending_reason_.store(static_cast<int>(reason),
                                          std::memory_order_relaxed);
                idr_pending_.store(true, std::memory_order_relaxed);
            } else {
                idr_pending_.store(false, std::memory_order_relaxed);
                idr_pending_reason_.store(
                    static_cast<int>(brp::diag::FrameReason::None),
                    std::memory_order_relaxed);
            }
        }
        // If sent, any request queued while the request was in flight stays
        // pending for the next ServiceIdr tick.
    }
}

brp::diag::TraceRing* Streaming::TraceRingFor(
    brp::diag::TelemetryRingId ring) {
    switch (ring) {
        case brp::diag::TelemetryRingId::Decode:
            return &decode_trace_;
        case brp::diag::TelemetryRingId::Take:
            return &take_trace_;
        case brp::diag::TelemetryRingId::Control:
            return &control_trace_;
        default:
            return nullptr;
    }
}

const brp::diag::TraceRing* Streaming::TraceRingFor(
    brp::diag::TelemetryRingId ring) const {
    switch (ring) {
        case brp::diag::TelemetryRingId::Decode:
            return &decode_trace_;
        case brp::diag::TelemetryRingId::Take:
            return &take_trace_;
        case brp::diag::TelemetryRingId::Control:
            return &control_trace_;
        default:
            return nullptr;
    }
}

std::size_t Streaming::DrainTelemetry(brp::diag::TelemetryRingId ring,
                                      brp::diag::FrameTrace* out,
                                      std::size_t max) {
    brp::diag::TraceRing* trace_ring = TraceRingFor(ring);
    return trace_ring ? trace_ring->Drain(out, max) : 0;
}

brp::diag::TelemetryRingStats Streaming::TelemetryStats(
    brp::diag::TelemetryRingId ring) const {
    const brp::diag::TraceRing* trace_ring = TraceRingFor(ring);
    if (!trace_ring) {
        return {};
    }
    brp::diag::TelemetryRingStats stats;
    stats.size = trace_ring->Size();
    stats.dropped = trace_ring->Dropped();
    return stats;
}

void Streaming::TraceFrame(brp::diag::TraceRing& ring,
                           const media::DecodedFrame& frame,
                           brp::diag::FrameStage stage,
                           brp::diag::FrameDisposition disposition,
                           brp::diag::FrameReason reason,
                           std::uint32_t queue_depth,
                           std::uint32_t queue_depth_at_take) {
    if (!brp::diag::TraceEnabled()) {
        return;
    }
    const std::uint64_t now_qpc = brp::diag::QpcNow();
    brp::diag::FrameTrace trace;
    trace.session_id = frame.session_id;
    trace.source_id = frame.id;
    trace.qpc = now_qpc;
    trace.qpc_decode_start = frame.qpc_decode_start;
    trace.qpc_receive_end = frame.qpc_receive_end;
    trace.qpc_decode_end = frame.qpc_decode_end;
    trace.qpc_sample_start = frame.qpc_sample_start;
    trace.qpc_sample_end = frame.qpc_sample_end;
    trace.qpc_enqueued = frame.qpc_enqueued;
    trace.queue_depth = queue_depth;
    trace.queue_depth_at_take = queue_depth_at_take;
    // Queue residence starts at insertion, not at decoder completion. Queue
    // insertion events themselves have zero residence.
    if ((stage == brp::diag::FrameStage::Take ||
         stage == brp::diag::FrameStage::Discard) &&
        frame.qpc_enqueued != 0 && now_qpc >= frame.qpc_enqueued) {
        trace.queue_wait_us = static_cast<std::uint32_t>(std::min<double>(
            4294967295.0,
            brp::diag::QpcDeltaUs(frame.qpc_enqueued, now_qpc)));
    }
    trace.transport_seq = frame.transport_seq;
    trace.sample_zero = frame.sample_zero;
    trace.sample_changed = frame.sample_changed;
    trace.stage = static_cast<std::uint8_t>(stage);
    trace.disposition = static_cast<std::uint8_t>(disposition);
    trace.reason = static_cast<std::uint8_t>(reason);
    trace.sample_source = static_cast<std::uint8_t>(frame.sample_source);
    trace.duplicate_class = static_cast<std::uint8_t>(frame.duplicate_class);
    trace.flags = frame.telemetry_flags;
    ring.Push(trace);

    // Never do console/file I/O while the caller may hold frame_mutex_. Copy
    // the latest trace into a single deferred slot; FlushVerboseTelemetry runs
    // outside the lock and applies the one-line-per-second rate limit.
    if (brp::diag::TraceVerbose()) {
        std::unique_lock<std::mutex> lock(verbose_mutex_, std::try_to_lock);
        if (lock.owns_lock()) {
            verbose_trace_ = trace;
            verbose_pending_.store(true, std::memory_order_release);
        }
    }
}

void Streaming::FlushVerboseTelemetry() {
    if (!brp::diag::TraceVerbose()) {
        verbose_pending_.store(false, std::memory_order_relaxed);
        return;
    }
    if (!verbose_pending_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    brp::diag::FrameTrace trace;
    {
        std::lock_guard<std::mutex> lock(verbose_mutex_);
        trace = verbose_trace_;
    }
    const std::uint64_t now_qpc = brp::diag::QpcNow();
    const std::uint64_t last =
        last_trace_verbose_qpc_.load(std::memory_order_relaxed);
    if (last != 0 &&
        now_qpc - last <
            static_cast<std::uint64_t>(brp::diag::QpcFrequency())) {
        return;
    }
    last_trace_verbose_qpc_.store(now_qpc, std::memory_order_relaxed);
    std::fprintf(
        stderr,
        "[frame-trace] session=%llu source=%llu stage=%u disp=%u "
        "reason=%u depth=%u/%u sample=%u zero=%d changed=%d\n",
        static_cast<unsigned long long>(trace.session_id),
        static_cast<unsigned long long>(trace.source_id),
        static_cast<unsigned>(trace.stage),
        static_cast<unsigned>(trace.disposition),
        static_cast<unsigned>(trace.reason), trace.queue_depth,
        trace.queue_depth_at_take, static_cast<unsigned>(trace.sample_source),
        trace.sample_zero, trace.sample_changed);
}

void Streaming::BeginSessionTelemetry() {
    ++session_epoch_;
    dispositions_.Reset();
    // Do not reset the trace rings here. Records from the previous session
    // carry their session_id and remain drainable across a restart; resetting
    // them would silently lose telemetry that a consumer has not read yet.
    // A deferred verbose record is also left for the next flush.
    last_trace_verbose_qpc_.store(0, std::memory_order_relaxed);
    stats_queue3_events_.store(0);
    stats_queue3_trims_.store(0);
    stats_queue3_fresh_drops_.store(0);
    stats_queue3_stale_drops_.store(0);
    stats_queue3_duplicate_drops_.store(0);
    queue_pressure_peak_.store(0);
    queue_pressure_seq_.store(0);
    stats_duplicate_exact_drops_.store(0);
    stats_near_duplicate_drops_.store(0);
    duplicate_exact_drops_total_.store(0);
    near_duplicate_drops_total_.store(0);
    stats_idr_feed_failed_.store(0);
    stats_idr_watchdog_.store(0);
    stats_idr_queue_overflow_.store(0);
    ResetIdrState();
}

bool Streaming::TakeFrameNow(media::DecodedFrame& out) {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    if (frames_.empty()) {
        last_queue_ = 0;
        return false;
    }
    const int entry_depth = static_cast<int>(frames_.size());
    out = std::move(frames_.front());
    frames_.pop_front();
    dispositions_.submitted.fetch_add(1, std::memory_order_relaxed);
    TraceFrame(take_trace_, out, brp::diag::FrameStage::Take,
               brp::diag::FrameDisposition::Submitted,
               brp::diag::FrameReason::None,
               static_cast<std::uint32_t>(frames_.size()),
               static_cast<std::uint32_t>(entry_depth));
    if (!out.duplicate) {
        unique_submitted_total_.fetch_add(1);
    }
    last_queue_ = static_cast<int>(frames_.size());
    return true;
}

void Streaming::DiscardQueuedFrames(bool teardown) {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    for (const auto& frame : frames_) {
        if (!frame.duplicate) {
            // Near-duplicate is a trim-layer classification, not a loss of
            // source identity. Keep the existing unique-discard semantics.
            unique_discarded_total_.fetch_add(1);
        }
        if (teardown) {
            if (frame.duplicate) {
                dispositions_.teardown_decoded_duplicate.fetch_add(
                    1, std::memory_order_relaxed);
            } else if (frame.near_duplicate) {
                dispositions_.teardown_decoded_near.fetch_add(
                    1, std::memory_order_relaxed);
            } else {
                dispositions_.teardown_decoded_unique.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
        dispositions_.discarded.fetch_add(1, std::memory_order_relaxed);
        TraceFrame(control_trace_, frame, brp::diag::FrameStage::Discard,
                   teardown ? brp::diag::FrameDisposition::DiscardedAtTeardown
                            : brp::diag::FrameDisposition::Discarded,
                   teardown ? brp::diag::FrameReason::Teardown
                            : brp::diag::FrameReason::None,
                   static_cast<std::uint32_t>(frames_.size()));
    }
    frames_.clear();
    last_queue_ = 0;
    primed_ = false;
    ordered_emergency_ = 0;
}

bool Streaming::NoteUniqueDrop(const media::DecodedFrame& frame) {
    const double now_ms =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    const double age_ms = now_ms - frame.decoded_ms;
    const bool fresh =
        IsFreshUniqueDrop(age_ms, measured_content_fps_.load(std::memory_order_relaxed));
    if (fresh) {
        stats_fresh_unique_drops_.fetch_add(1);
        dispositions_.fresh_unique_dropped.fetch_add(1,
                                                     std::memory_order_relaxed);
    } else {
        stats_stale_unique_drops_.fetch_add(1);
        dispositions_.stale_unique_dropped.fetch_add(1,
                                                     std::memory_order_relaxed);
    }
    if (age_ms >= 0.0 && age_ms <= 2000.0) {
        const long long age_us =
            static_cast<long long>(std::llround(age_ms * 1000.0));
        long long previous = stats_max_dropped_age_us_.load();
        while (age_us > previous &&
               !stats_max_dropped_age_us_.compare_exchange_weak(previous,
                                                                age_us)) {
        }
    }
    return fresh;
}

void Streaming::NoteDuplicateDrop(int count, bool near_only) {
    duplicate_drops_total_.fetch_add(count);
    stats_duplicate_drops_.fetch_add(count);
    if (near_only) {
        near_duplicate_drops_total_.fetch_add(count);
        stats_near_duplicate_drops_.fetch_add(count);
        dispositions_.near_duplicate_trimmed.fetch_add(
            static_cast<std::uint64_t>(count), std::memory_order_relaxed);
    } else {
        duplicate_exact_drops_total_.fetch_add(count);
        stats_duplicate_exact_drops_.fetch_add(count);
        dispositions_.duplicate_trimmed.fetch_add(
            static_cast<std::uint64_t>(count), std::memory_order_relaxed);
    }
}

bool Streaming::TakeFrameOrdered(media::DecodedFrame& out, int max_queue,
                                 QueuePressureSample* pressure) {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    ordered_mode_.store(true);
    if (frames_.empty()) {
        last_queue_ = 0;
        return false;
    }
    QueuePressureSample sample;
    const int entry_depth = static_cast<int>(frames_.size());
    const bool sampled = pressure != nullptr && QueuePressureObserved(entry_depth);
    if (sampled) {
        const double now_ms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count();
        sample.seq = queue_pressure_seq_.fetch_add(1) + 1;
        sample.depth = entry_depth;
        sample.configured_buffer = max_queue;
        sample.oldest_age_ms = FrameAgeMs(frames_.front().decoded_ms, now_ms);
        sample.newest_age_ms = FrameAgeMs(frames_.back().decoded_ms, now_ms);
        sample.head_duplicate = frames_.front().duplicate;
        sample.newest_duplicate = frames_.back().duplicate;
        for (const auto& frame : frames_) {
            sample.any_duplicate = sample.any_duplicate || frame.duplicate;
            sample.any_near_duplicate =
                sample.any_near_duplicate || frame.near_duplicate;
        }
        stats_queue3_events_.fetch_add(1);
        int peak = queue_pressure_peak_.load();
        while (entry_depth > peak &&
               !queue_pressure_peak_.compare_exchange_weak(peak, entry_depth)) {
        }
    }
    // A 30 fps game in a 60 fps container leaves an identical frame between
    // every pair. Discard every repeat, not only a repeat at the head: the
    // queue can be [unique, duplicate, unique] when a burst arrives, and
    // dropping the head unique frame there was a real fresh-frame drop even
    // though the duplicate was visually free. Never remove the last frame: a
    // static scene must still have something to present.
    while (frames_.size() > 1) {
        const int repeat = FindRepeatedFrameIndex(
            frames_, [](const media::DecodedFrame& frame) { return frame.duplicate; });
        if (repeat < 0) {
            break;
        }
        const media::DecodedFrame& dropped =
            frames_[static_cast<std::size_t>(repeat)];
        NoteDuplicateDrop(1, false);
        TraceFrame(take_trace_, dropped, brp::diag::FrameStage::Take,
                   brp::diag::FrameDisposition::DuplicateTrimmed,
                   brp::diag::FrameReason::QueueCapacity,
                   static_cast<std::uint32_t>(frames_.size()),
                   static_cast<std::uint32_t>(entry_depth));
        frames_.erase(frames_.begin() + repeat);
        if (sampled) {
            sample.dropped_duplicate = true;
            sample.dropped_total++;
            stats_queue3_duplicate_drops_.fetch_add(1);
            stats_queue3_trims_.fetch_add(1);
        }
    }
    const auto now = std::chrono::steady_clock::now();
    const double seconds =
        std::chrono::duration<double>(now - started_).count();
    // Frame buffer 0 means "no queue", but a bursty Wi-Fi link should not turn
    // into drops: buy one frame of slack when a burst arrives, and only give it
    // back after 10 s without a drop.
    if (seconds - last_ordered_recovery_ >= 5.0 &&
        seconds - last_ordered_drop_ >= 10.0) {
        const int depth = ordered_target_.load();
        if (depth > 1) {
            ordered_target_.store(depth - 1);
        }
        last_ordered_recovery_ = seconds;
    }
    if (seconds - last_ordered_drop_ > 2.0 && ordered_emergency_ > 0) {
        ordered_emergency_ = 0;
    }
    const int limit = std::clamp(max_queue, 1, 8);
    // A hard one-frame queue is the lowest-latency ordered mode. A single late
    // or bursty frame gets one emergency spare; a second observed backlog gets
    // one more instead of dropping a unique frame. The extra frames decay
    // after 5 s without a drop.
    int allowed = limit + (limit == 1 ? ordered_emergency_ : 0);
    if (limit > 1) {
        allowed = std::max(limit, ordered_target_.load() + 1);
    }
    while (static_cast<int>(frames_.size()) > allowed) {
        // Prefer a repeat anywhere over a unique frame. The leading pass above
        // removes exact duplicates; this pass also catches near-identical
        // frames whose classification was conservative. Both are visually free
        // and must not be counted as fresh unique drops.
        const int repeat = FindRepeatedFrameIndex(
            frames_, [](const media::DecodedFrame& frame) {
                return frame.duplicate || frame.near_duplicate;
            });
        if (repeat >= 0) {
            const media::DecodedFrame& dropped =
                frames_[static_cast<std::size_t>(repeat)];
            const bool near_only = !dropped.duplicate && dropped.near_duplicate;
            NoteDuplicateDrop(1, near_only);
            TraceFrame(take_trace_, dropped, brp::diag::FrameStage::Take,
                       near_only
                           ? brp::diag::FrameDisposition::NearDuplicateTrimmed
                           : brp::diag::FrameDisposition::DuplicateTrimmed,
                       sampled ? brp::diag::FrameReason::QueuePressure
                               : brp::diag::FrameReason::QueueCapacity,
                       static_cast<std::uint32_t>(frames_.size()),
                       static_cast<std::uint32_t>(entry_depth));
            frames_.erase(frames_.begin() + repeat);
            if (sampled) {
                sample.dropped_duplicate = true;
                sample.dropped_total++;
                stats_queue3_duplicate_drops_.fetch_add(1);
                stats_queue3_trims_.fetch_add(1);
            }
            continue;
        }
        if (limit == 1 && ordered_emergency_ < 1) {
            ++ordered_emergency_;
            last_ordered_drop_ = seconds;
            allowed = limit + ordered_emergency_;
            if (sampled) {
                sample.emergency_raised = true;
            }
            continue;
        }
        if (limit > 1 && ordered_target_.load() < 3) {
            ordered_target_.store(ordered_target_.load() + 1);
            last_ordered_drop_ = seconds;
            last_ordered_recovery_ = seconds;
            allowed = std::max(limit, ordered_target_.load() + 1);
            if (sampled) {
                sample.target_raised = true;
            }
            continue;
        }
        const media::DecodedFrame& dropped = frames_.front();
        const bool fresh = NoteUniqueDrop(dropped);
        TraceFrame(take_trace_, dropped, brp::diag::FrameStage::Take,
                   fresh ? brp::diag::FrameDisposition::FreshUniqueDropped
                         : brp::diag::FrameDisposition::StaleUniqueDropped,
                   sampled ? brp::diag::FrameReason::QueuePressure
                           : brp::diag::FrameReason::QueueCapacity,
                   static_cast<std::uint32_t>(frames_.size()),
                   static_cast<std::uint32_t>(entry_depth));
        frames_.pop_front();
        buffer_drops_.fetch_add(1);
        unique_drop_total_.fetch_add(1);
        last_ordered_drop_ = seconds;
        if (sampled) {
            sample.dropped_unique = true;
            sample.dropped_fresh = sample.dropped_fresh || fresh;
            sample.dropped_stale = sample.dropped_stale || !fresh;
            sample.dropped_total++;
            stats_queue3_trims_.fetch_add(1);
            if (fresh) {
                stats_queue3_fresh_drops_.fetch_add(1);
            } else {
                stats_queue3_stale_drops_.fetch_add(1);
            }
        }
    }
    out = std::move(frames_.front());
    frames_.pop_front();
    dispositions_.submitted.fetch_add(1, std::memory_order_relaxed);
    TraceFrame(take_trace_, out, brp::diag::FrameStage::Take,
               brp::diag::FrameDisposition::Submitted,
               brp::diag::FrameReason::None,
               static_cast<std::uint32_t>(frames_.size()), entry_depth);
    if (!out.duplicate) {
        unique_submitted_total_.fetch_add(1);
    }
    last_queue_ = static_cast<int>(frames_.size());
    if (sampled) {
        sample.allowed = allowed;
        sample.remaining_depth = last_queue_;
        *pressure = sample;
    }
    return true;
}

bool Streaming::TakeFrame(media::DecodedFrame& out, int buffer, bool paced,
                          QueuePressureSample* pressure) {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    ordered_mode_.store(false);
    const auto now = std::chrono::steady_clock::now();
    const double seconds =
        std::chrono::duration<double>(now - started_).count();
    const int max_buffer = std::clamp(buffer, 0, 6);
    // Adaptive ceiling: up to two frames above the setting, never above 3. A
    // bursty Wi-Fi link gets ~33 ms of slack without the user touching the
    // setting; 0 stays the explicit lowest-latency mode.
    const int ceiling = max_buffer == 0 ? 0 : max_buffer;

    if (frames_.empty()) {
        primed_ = false;
        // An empty queue while streaming means the producer is behind. Add one
        // frame of slack only when the previous drought was long ago (jitter),
        // not when the source is persistently slower than the display (raising
        // would just add repeats). At most one step per drought.
        if (state_.load() == StreamState::Streaming && max_buffer > 0 &&
            seconds - last_drought_ >= 3.0) {
            const int target = buffer_target_.load();
            if (target < ceiling) {
                buffer_target_.store(target + 1);
            }
            last_drought_ = seconds;
            last_recovery_ = seconds;
        }
        return false;
    }

    QueuePressureSample sample;
    const int entry_depth = static_cast<int>(frames_.size());
    const bool sampled = pressure != nullptr && QueuePressureObserved(entry_depth);
    if (sampled) {
        const double now_ms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count();
        sample.depth = entry_depth;
        sample.configured_buffer = max_buffer;
        sample.oldest_age_ms = FrameAgeMs(frames_.front().decoded_ms, now_ms);
        sample.newest_age_ms = FrameAgeMs(frames_.back().decoded_ms, now_ms);
        sample.head_duplicate = frames_.front().duplicate;
        sample.newest_duplicate = frames_.back().duplicate;
        for (const auto& frame : frames_) {
            sample.any_duplicate = sample.any_duplicate || frame.duplicate;
            sample.any_near_duplicate =
                sample.any_near_duplicate || frame.near_duplicate;
        }
    }

    // A console in a 30/48 fps mode still sends 60 fps by repeating frames.
    // Discard a repeated frame at the head before the queue-depth guard can
    // drop a unique frame; that guard was the source of the 3-5 visible skips
    // per second. The previous unique frame was already shown, so this is
    // visually free.
    while (frames_.size() > 1 && frames_.front().duplicate) {
        const media::DecodedFrame& dropped = frames_.front();
        NoteDuplicateDrop(1, false);
        TraceFrame(take_trace_, dropped, brp::diag::FrameStage::Take,
                   brp::diag::FrameDisposition::DuplicateTrimmed,
                   sampled ? brp::diag::FrameReason::QueuePressure
                           : brp::diag::FrameReason::QueueCapacity,
                   static_cast<std::uint32_t>(frames_.size()),
                   static_cast<std::uint32_t>(entry_depth));
        frames_.pop_front();
        if (sampled) {
            sample.dropped_duplicate = true;
            sample.dropped_total++;
            stats_queue3_duplicate_drops_.fetch_add(1);
            stats_queue3_trims_.fetch_add(1);
        }
    }

    if (paced) {
        // The presentation loop owns the cadence (see App::video_phase_): it
        // calls this only on a frame slot, so all this has to do is hand over
        // the oldest frame and keep at most one spare. Emitting the oldest
        // preserves order; any deeper queue is latency without benefit.
        while (frames_.size() > 2) {
            const media::DecodedFrame& dropped = frames_.front();
            if (dropped.duplicate || dropped.near_duplicate) {
                const bool near_only = !dropped.duplicate && dropped.near_duplicate;
                NoteDuplicateDrop(1, near_only);
                TraceFrame(take_trace_, dropped, brp::diag::FrameStage::Take,
                           near_only
                               ? brp::diag::FrameDisposition::NearDuplicateTrimmed
                               : brp::diag::FrameDisposition::DuplicateTrimmed,
                           sampled ? brp::diag::FrameReason::QueuePressure
                                   : brp::diag::FrameReason::QueueCapacity,
                           static_cast<std::uint32_t>(frames_.size()),
                           static_cast<std::uint32_t>(entry_depth));
                if (sampled) {
                    sample.dropped_duplicate = true;
                    sample.dropped_total++;
                    stats_queue3_duplicate_drops_.fetch_add(1);
                }
            } else {
                const bool fresh = NoteUniqueDrop(dropped);
                TraceFrame(take_trace_, dropped, brp::diag::FrameStage::Take,
                           fresh
                               ? brp::diag::FrameDisposition::FreshUniqueDropped
                               : brp::diag::FrameDisposition::StaleUniqueDropped,
                           sampled ? brp::diag::FrameReason::QueuePressure
                                   : brp::diag::FrameReason::QueueCapacity,
                           static_cast<std::uint32_t>(frames_.size()),
                           static_cast<std::uint32_t>(entry_depth));
                buffer_drops_.fetch_add(1);
                unique_drop_total_.fetch_add(1);
                if (sampled) {
                    sample.dropped_unique = true;
                    sample.dropped_fresh = sample.dropped_fresh || fresh;
                    sample.dropped_stale = sample.dropped_stale || !fresh;
                    sample.dropped_total++;
                    if (fresh) {
                        stats_queue3_fresh_drops_.fetch_add(1);
                    } else {
                        stats_queue3_stale_drops_.fetch_add(1);
                    }
                }
            }
            if (sampled) {
                stats_queue3_trims_.fetch_add(1);
            }
            frames_.pop_front();
        }
        out = std::move(frames_.front());
        frames_.pop_front();
        dispositions_.submitted.fetch_add(1, std::memory_order_relaxed);
        TraceFrame(take_trace_, out, brp::diag::FrameStage::Take,
                   brp::diag::FrameDisposition::Submitted,
                   brp::diag::FrameReason::None,
                   static_cast<std::uint32_t>(frames_.size()), entry_depth);
        if (!out.duplicate) {
            unique_submitted_total_.fetch_add(1);
        }
        last_queue_ = static_cast<int>(frames_.size());
        if (sampled) {
            sample.seq = queue_pressure_seq_.fetch_add(1) + 1;
            sample.allowed = 2;
            sample.remaining_depth = last_queue_;
            *pressure = sample;
            stats_queue3_events_.fetch_add(1);
            int peak = queue_pressure_peak_.load();
            while (sample.depth > peak &&
                   !queue_pressure_peak_.compare_exchange_weak(peak, sample.depth)) {
            }
        }
        return true;
    }

    // Give latency back one frame at a time, but only after a calm period: a
    // jittery link used to drop, shrink after 5 s and drop again forever.
    if (seconds - last_recovery_ >= 5.0 && seconds - last_drop_ >= 10.0) {
        const int target = buffer_target_.load();
        if (target > 1) {
            buffer_target_.store(target - 1);
        }
        last_recovery_ = seconds;
    }

    // "Buffer 0" means lowest steady-state latency, not "never adapt". A
    // Wi-Fi burst or a decode hitch raises buffer_target_ via NoteLoss(); give
    // the presenter one frame of slack while that recovery is in progress and
    // let it decay back to zero after the calm window. This is the difference
    // between a visible skip and a 16 ms cushion that disappears on its own.
    const int target = BufferedQueueTarget(
        max_buffer, buffer_target_.load(), buffer_floor_.load());
    const int wanted = target + 1;
    // Prime the buffer once, then present every tick. Waiting on every tick
    // would halve the frame rate whenever the producer is slightly slower than
    // the display; waiting only while unprimed keeps playback at the producer
    // rate and rebuilds the buffer after a real dropout.
    if (!primed_) {
        if (static_cast<int>(frames_.size()) < wanted) {
            return false;
        }
        primed_ = true;
    }
    // Bound latency: keep at most the target depth. The old `wanted + 2`
    // allowance let a 30 fps stream sit three frames deep, which is ~100 ms of
    // frame age before the AI or the presenter even sees it. Drop one per tick
    // when the queue is over target; the producer refills on the next decode.
    if (static_cast<int>(frames_.size()) > wanted) {
        // Prefer discarding a repeated frame. A console in a 30/48 fps mode
        // still sends 60 fps with duplicates; dropping the oldest unique frame
        // caused the 3-5 visible skips a second. A duplicate is visually free.
        // Match TakeFrameOrdered: near-identical frames are safe to discard
        // before a unique frame, and count as duplicate drops, not fresh drops.
        const auto duplicate = std::find_if(
            frames_.begin(), frames_.end(),
            [](const media::DecodedFrame& frame) {
                return frame.duplicate || frame.near_duplicate;
            });
        if (duplicate != frames_.end()) {
            const media::DecodedFrame& dropped = *duplicate;
            const bool near_only = !dropped.duplicate && dropped.near_duplicate;
            NoteDuplicateDrop(1, near_only);
            TraceFrame(take_trace_, dropped, brp::diag::FrameStage::Take,
                       near_only
                           ? brp::diag::FrameDisposition::NearDuplicateTrimmed
                           : brp::diag::FrameDisposition::DuplicateTrimmed,
                       sampled ? brp::diag::FrameReason::QueuePressure
                               : brp::diag::FrameReason::QueueCapacity,
                       static_cast<std::uint32_t>(frames_.size()),
                       static_cast<std::uint32_t>(entry_depth));
            frames_.erase(duplicate);
            if (sampled) {
                sample.dropped_duplicate = true;
                sample.dropped_total++;
                stats_queue3_duplicate_drops_.fetch_add(1);
                stats_queue3_trims_.fetch_add(1);
            }
        } else {
            const int depth = buffer_target_.load();
            if (depth < ceiling) {
                // The producer arrived in a burst. Buying one frame of slack
                // costs ~16.7 ms and avoids throwing the burst away.
                buffer_target_.store(depth + 1);
                if (sampled) {
                    sample.target_raised = true;
                }
            }
            last_recovery_ = seconds;
            last_drop_ = seconds;
            const media::DecodedFrame& dropped = frames_.front();
            const bool fresh = NoteUniqueDrop(dropped);
            TraceFrame(take_trace_, dropped, brp::diag::FrameStage::Take,
                       fresh
                           ? brp::diag::FrameDisposition::FreshUniqueDropped
                           : brp::diag::FrameDisposition::StaleUniqueDropped,
                       sampled ? brp::diag::FrameReason::QueuePressure
                               : brp::diag::FrameReason::QueueCapacity,
                       static_cast<std::uint32_t>(frames_.size()),
                       static_cast<std::uint32_t>(entry_depth));
            frames_.pop_front();
            buffer_drops_.fetch_add(1);
            unique_drop_total_.fetch_add(1);
            if (sampled) {
                sample.dropped_unique = true;
                sample.dropped_fresh = sample.dropped_fresh || fresh;
                sample.dropped_stale = sample.dropped_stale || !fresh;
                sample.dropped_total++;
                stats_queue3_trims_.fetch_add(1);
                if (fresh) {
                    stats_queue3_fresh_drops_.fetch_add(1);
                } else {
                    stats_queue3_stale_drops_.fetch_add(1);
                }
            }
        }
    }

    out = std::move(frames_.front());
    frames_.pop_front();
    dispositions_.submitted.fetch_add(1, std::memory_order_relaxed);
    TraceFrame(take_trace_, out, brp::diag::FrameStage::Take,
               brp::diag::FrameDisposition::Submitted,
               brp::diag::FrameReason::None,
               static_cast<std::uint32_t>(frames_.size()), entry_depth);
    if (!out.duplicate) {
        unique_submitted_total_.fetch_add(1);
    }
    last_queue_ = static_cast<int>(frames_.size());
    if (sampled) {
        sample.seq = queue_pressure_seq_.fetch_add(1) + 1;
        sample.allowed = wanted;
        sample.remaining_depth = last_queue_;
        *pressure = sample;
        stats_queue3_events_.fetch_add(1);
        int peak = queue_pressure_peak_.load();
        while (sample.depth > peak &&
               !queue_pressure_peak_.compare_exchange_weak(peak, sample.depth)) {
        }
    }
    return true;
}

Streaming::StreamStats Streaming::ConsumeStats() {
    StreamStats stats;
    stats.session_id = session_epoch_.load(std::memory_order_relaxed);
    const auto now = std::chrono::steady_clock::now();
    stats.elapsed = std::chrono::duration<double>(now - stats_started_).count();
    stats_started_ = now;
    stats.frames = stats_frames_.exchange(0);
    stats.unique_frames = stats_unique_frames_.exchange(0);
    if (stats.elapsed > 0.2 && stats.unique_frames > 0) {
        const int fps = static_cast<int>(
            std::llround(static_cast<double>(stats.unique_frames) / stats.elapsed));
        measured_content_fps_.store(std::clamp(fps, 24, 120));
    }
    stats.lost = stats_lost_.exchange(0);
    const int count = stats_decode_count_.exchange(0);
    const long long total_us = stats_decode_us_.exchange(0);
    const long long max_us = stats_decode_max_us_.exchange(0);
    const long long bytes = stats_bytes_.exchange(0);
    stats.decode_ms_avg = count > 0 ? static_cast<double>(total_us) / count / 1000.0 : 0.0;
    stats.decode_ms_max = static_cast<double>(max_us) / 1000.0;
    stats.kbps = stats.elapsed > 0.0 ? static_cast<double>(bytes) * 8.0 / stats.elapsed / 1000.0
                                     : 0.0;
    const int arrivals = stats_arrival_count_.exchange(0);
    const long long arrival_us = stats_arrival_us_.exchange(0);
    stats.arrival_ms = arrivals > 0
                           ? static_cast<double>(arrival_us) / arrivals / 1000.0
                           : 0.0;
    stats.arrival_outliers = stats_arrival_outliers_.exchange(0);
    stats.buffer = ordered_mode_.load() ? std::max(0, ordered_target_.load() - 1)
                                        : buffer_target_.load();
    stats.buffer_drops = buffer_drops_.exchange(0);
    stats.duplicate_drops = stats_duplicate_drops_.exchange(0);
    stats.duplicate_exact_drops = stats_duplicate_exact_drops_.exchange(0);
    stats.near_duplicate_drops = stats_near_duplicate_drops_.exchange(0);
    stats.encoded_drops = stats_video_queue_drops_.exchange(0);
    stats.encoded_queue = video_queue_depth_.load(std::memory_order_relaxed);
    stats.encoded_peak = video_queue_peak_.exchange(0);
    stats.idr_requests = stats_idr_requests_.exchange(0);
    stats.idr_feed_failed = stats_idr_feed_failed_.exchange(0);
    stats.idr_watchdog = stats_idr_watchdog_.exchange(0);
    stats.idr_queue_overflow = stats_idr_queue_overflow_.exchange(0);
    stats.stale_unique_drops = stats_stale_unique_drops_.exchange(0);
    stats.fresh_unique_drops = stats_fresh_unique_drops_.exchange(0);
    stats.fec_failures = stats_fec_failures_.exchange(0);
    stats.chiaki_idr_recoveries = stats_chiaki_idr_recoveries_.exchange(0);
    stats.recovered_frames = stats_recovered_frames_.exchange(0);
    stats.decoded_queue_peak = decoded_queue_peak_.exchange(0);
    stats.max_dropped_age_ms =
        static_cast<double>(stats_max_dropped_age_us_.exchange(0)) / 1000.0;
    stats.queue3_events = stats_queue3_events_.exchange(0);
    stats.queue3_trims = stats_queue3_trims_.exchange(0);
    stats.queue3_fresh_drops = stats_queue3_fresh_drops_.exchange(0);
    stats.queue3_stale_drops = stats_queue3_stale_drops_.exchange(0);
    stats.queue3_duplicate_drops = stats_queue3_duplicate_drops_.exchange(0);
    stats.queue_pressure_peak = queue_pressure_peak_.exchange(0);
    const int wait_count = stats_encode_wait_count_.exchange(0);
    const long long wait_us = stats_encode_wait_us_.exchange(0);
    stats.encoded_wait_ms =
        wait_count > 0 ? static_cast<double>(wait_us) / wait_count / 1000.0 : 0.0;
    stats.encoded_wait_max_ms =
        static_cast<double>(stats_encode_wait_max_us_.exchange(0)) / 1000.0;
    {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        stats.queue = last_queue_;
        stats.queue_live = static_cast<int>(frames_.size());
    }
    return stats;
}

int Streaming::frame_count() const {
    return frame_count_.load();
}

double Streaming::fps() const {
    const int frames = frame_count_.load();
    if (frames < 2) {
        return 0.0;
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
    return seconds > 0.0 ? frames / seconds : 0.0;
}

void Streaming::SendController(const PadState& pad) {
    std::lock_guard<std::mutex> api(api_mutex_);
    if (!initialised_) {
        return;
    }

    ChiakiControllerState next = controller_state_;
    next.buttons = MapButtons(pad.buttons);
    next.l2_state = static_cast<uint8_t>(pad.l2 * 255.0f);
    next.r2_state = static_cast<uint8_t>(pad.r2 * 255.0f);
    next.left_x = static_cast<int16_t>(pad.lx * 32767.0f);
    next.left_y = static_cast<int16_t>(-pad.ly * 32767.0f);
    next.right_x = static_cast<int16_t>(pad.rx * 32767.0f);
    next.right_y = static_cast<int16_t>(-pad.ry * 32767.0f);

    // Touchpad: two fingers, tracked by report slot. Coordinates are already in
    // the console's native range (0..1919 / 0..1079).
    for (int i = 0; i < 2; ++i) {
        const TouchPoint& touch = pad.touch[i];
        if (touch.active) {
            if (!touch_active_[i]) {
                const int8_t id = chiaki_controller_state_start_touch(&next, touch.x, touch.y);
                if (id >= 0) {
                    touch_ids_[i] = static_cast<uint8_t>(id);
                    touch_active_[i] = true;
                }
            } else {
                chiaki_controller_state_set_touch_pos(&next, touch_ids_[i], touch.x, touch.y);
            }
        } else if (touch_active_[i]) {
            chiaki_controller_state_stop_touch(&next, touch_ids_[i]);
            touch_active_[i] = false;
            touch_ids_[i] = 0xFF;
        }
    }

    // Motion: DualSense reports 1/1024 deg/s gyro and 1/8192 g accelerometer;
    // chiaki expects rad/s and g, plus a Madgwick quaternion the console uses.
    if (motion_enabled_) {
        constexpr float kDegToRad = 0.017453292519943295f;
        chiaki_orientation_tracker_update(
            &tracker_, pad.gyro_dps[0] * kDegToRad, pad.gyro_dps[1] * kDegToRad,
            pad.gyro_dps[2] * kDegToRad, pad.accel_g[0], pad.accel_g[1], pad.accel_g[2],
            &accel_zero_, false, static_cast<uint32_t>(chiaki_time_now_monotonic_us()));
        chiaki_orientation_tracker_apply_to_controller_state(&tracker_, &next);
    }

    const bool buttons_changed = next.buttons != controller_state_.buttons;
    if (chiaki_controller_state_equals(&next, &controller_state_)) {
        return;
    }
    controller_state_ = next;
    chiaki_session_set_controller_state(&session_, &controller_state_);
    // Stamp deliberate button changes for the input-to-first-frame probe. Stick
    // noise changes constantly and would always measure the next frame interval.
    if (buttons_changed) {
        input_change_us_.store(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }
}

}  // namespace brp::session
