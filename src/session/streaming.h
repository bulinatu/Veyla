#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <chiaki/controller.h>
#include <chiaki/orientation.h>
#include <chiaki/session.h>

#include "audio/audio_engine.h"
#include "media/decoder.h"
#include "platform/gamepad.h"
#include "session/adaptive.h"
#include "session/profile.h"

namespace brp::session {

enum class StreamState {
    Idle,
    Connecting,
    Streaming,
    Failed,
};

class Streaming {
public:
    Streaming() = default;
    ~Streaming();

    Streaming(const Streaming&) = delete;
    Streaming& operator=(const Streaming&) = delete;

    // Audio sink target (optional).
    void SetAudio(audio::Engine* engine) { audio_.store(engine); }

    bool Start(const Profile& profile, int width, int height, int bitrate, std::string& error);
    void Stop();

    StreamState state() const { return state_.load(); }
    std::string message() const;
    // libchiaki log callback: counts transport recovery without treating it as
    // a Veyla-issued IDR request.
    void OnChiakiLog(const char* message);

    // Adaptive jitter buffer: `buffer` is the maximum number of decoded frames
    // to hold. The target starts at one frame (low latency), rises on an empty
    // queue while streaming, and falls back after a stable period.
    // `paced` is used when the caller already decides the display cadence: the
    // frame is taken from the front and at most two frames of latency are kept.
    bool TakeFrame(media::DecodedFrame& out, int buffer, bool paced = false,
                   QueuePressureSample* pressure = nullptr);
    // Pops the oldest decoded frame immediately, keeping every frame in order.
    // Used for frame generation, where a skipped input slot starves the
    // generator and shows up as a dropped output frame.
    // Pops the newest decoded frame and discards older ones. Used by the
    // frame generator, where a stale queued frame is pure latency.
    bool TakeNewestFrame(media::DecodedFrame& out);
    // Pops the oldest decoded frame, preserving order. Frames are dropped only
    // when the backlog exceeds `max_queue`, so a short network burst is played
    // out instead of skipped. Used by the generator feed and the video path.
    // When `pressure` is non-null it receives a snapshot only if the queue was
    // at the pressure threshold (three or more frames) at entry.
    bool TakeFrameOrdered(media::DecodedFrame& out, int max_queue,
                          QueuePressureSample* pressure = nullptr);
    // Packet loss: buy one frame of slack so a retransmit can still be shown.
    void NoteLoss();
    bool TakeFrameNow(media::DecodedFrame& out);
    // Drop pre-watch frames without changing drop/duplicate counters or the
    // adaptive policy. Used when the Watch view starts: those frames were
    // never shown and must not pollute steady-state diagnostics.
    void DiscardQueuedFrames();
    std::uint64_t UniqueDiscarded() const { return unique_discarded_total_.load(); }
    // Blocks until a decoded frame is queued or the timeout expires. Used by
    // the frame generator so it wakes on a frame instead of polling.
    bool WaitForFrame(int timeout_ms);
    int buffer_target() const { return buffer_target_.load(); }
    void SetBufferFloor(int floor) {
        buffer_floor_.store(std::clamp(floor, 1, 3));
    }
    int queue_depth();
    int buffer_drops() const { return buffer_drops_.load(); }
    std::uint64_t UniqueDrops() const { return unique_drop_total_.load(); }
    std::uint64_t UniqueReceived() const { return unique_received_total_.load(); }
    std::uint64_t UniqueSubmitted() const { return unique_submitted_total_.load(); }
    double UniqueIntervalMs() const {
        return static_cast<double>(unique_interval_us_.load(std::memory_order_relaxed)) /
               1000.0;
    }
    int DuplicateDrops() const { return duplicate_drops_total_.load(); }
    int video_queue_drops() const { return video_queue_drops_.load(); }

    struct StreamStats {
        int frames = 0;
        int lost = 0;
        double decode_ms_avg = 0.0;
        double decode_ms_max = 0.0;
        double kbps = 0.0;
        int queue = 0;
        int buffer = 0;
        int buffer_drops = 0;
        int duplicate_drops = 0;
        // Compressed access units dropped because the decode thread fell
        // behind a burst. These are not RTP loss: the console delivered them,
        // the client ran out of encoded queue and had to ask for an IDR.
        int encoded_drops = 0;
        int encoded_queue = 0;
        int encoded_peak = 0;
        int idr_requests = 0;
        // Decoded-queue drops split by age. A stale frame is deliberately
        // discarded after a burst; a fresh unique frame is a real pacing miss.
        int stale_unique_drops = 0;
        int fresh_unique_drops = 0;
        // Transport recovery is separate from Veyla's own IDR requests:
        // FEC failures and chiaki's internal IDR wait are logged by libchiaki,
        // while the `recovered` flag accompanies a video sample after recovery.
        int fec_failures = 0;
        int chiaki_idr_recoveries = 0;
        int recovered_frames = 0;
        int decoded_queue_peak = 0;
        double max_dropped_age_ms = 0.0;
        // Queue-pressure correlation. These are counted only when the decoded
        // queue is at three or more frames; fresh/stale/duplicate split the
        // trims made at that pressure. They are not additional drop counters.
        int queue3_events = 0;
        int queue3_trims = 0;
        int queue3_fresh_drops = 0;
        int queue3_stale_drops = 0;
        int queue3_duplicate_drops = 0;
        int queue_pressure_peak = 0;
        // Time an access unit spent between the RTP callback and the decoder
        // waking up. Large values prove the "deep queue" is hiding a decoder
        // stall; near-zero values prove the depth is idle resilience.
        double encoded_wait_ms = 0.0;
        double encoded_wait_max_ms = 0.0;
        int unique_frames = 0;
        // Interval between decoded frames: this is the source cadence the
        // presentation grid has to follow. `arrival_outliers` counts frames
        // that arrived more than ~3.5 ms off the nominal 16.7 ms.
        double arrival_ms = 0.0;
        int arrival_outliers = 0;
        double elapsed = 0.0;
    };
    // Returns the counters collected since the previous call and resets them.
    StreamStats ConsumeStats();

    int frame_count() const;
    int audio_frames() const { return audio_frames_.load(); }
    double fps() const;
    std::string decoder_name() const { return decoder_.backend_name(); }
    media::CpuFramePoolStats CpuPoolStats() const { return decoder_.cpu_pool_stats(); }

    // Optional shared D3D11 device (from the presenter) and whether the CPU
    // needs RGBA pixels. Both are set by the shell before/while streaming.
    void SetExternalDevice(void* device, void* context) {
        decoder_.SetExternalDevice(device, context);
    }
    void SetCpuPixels(bool cpu) { decoder_.SetCpuPixels(cpu); }
    bool shared_device() const { return decoder_.shared_device(); }

    void SendController(const PadState& pad);
    void SetMotionEnabled(bool enabled) { motion_enabled_ = enabled; }

    // Diagnostic: time from a controller state change to the first decoded
    // frame after it. That is the console + encode + network + decode loop the
    // player actually feels (the client-side age is measured separately).
    double input_response_ms() const {
        const long long us = input_response_last_us_.load();
        return us >= 0 ? static_cast<double>(us) / 1000.0 : 0.0;
    }
    double input_response_avg_ms() const {
        const int n = input_response_count_.load();
        return n > 0 ? static_cast<double>(input_response_sum_us_.load()) / n / 1000.0
                     : 0.0;
    }
    int input_response_count() const { return input_response_count_.load(); }

    // Latest state pushed by the console (rumble, trigger effects, LEDs).
    // version() changes only when the console actually sent something.
    PadConsoleFeedback feedback() const;
    uint32_t feedback_version() const { return feedback_version_.load(); }

    // Haptics: the PS5 sends 3 kHz stereo int16 on its own sink. Returns true
    // when a new frame arrived, with the average |sample| per channel.
    bool TakeHaptics(uint16_t& left, uint16_t& right);

private:
    friend struct StreamingTestPeer;

    static bool VideoCallback(uint8_t* buf, size_t size, int32_t frames_lost, bool recovered,
                              void* user);
    static void EventCallback(ChiakiEvent* event, void* user);
    static void AudioHeaderCallback(ChiakiAudioHeader* header, void* user);
    static void AudioFrameCallback(uint8_t* buf, size_t size, void* user);
    static void HapticsFrameCallback(uint8_t* buf, size_t size, void* user);

    void OnVideo(uint8_t* buf, size_t size, int32_t frames_lost);
    void OnEvent(ChiakiEvent* event);
    void OnAudio(uint8_t* buf, size_t size);
    void OnHaptics(uint8_t* buf, size_t size);
    void NoteUniqueDrop(const media::DecodedFrame& frame);
    void NoteDuplicateDrop(int count = 1) {
        duplicate_drops_total_.fetch_add(count);
        stats_duplicate_drops_.fetch_add(count);
    }

    // Compressed access units are copied off chiaki's receive thread and
    // decoded here. Hardware-to-system transfer plus swscale costs several
    // milliseconds per frame; doing that inline delayed RTP reads and turned
    // decoder spikes into packet loss.
    void DecodeThreadMain();

    bool OpenAudioDecoder(std::string& error);

    ChiakiSession session_{};
    ChiakiLog log_{};
    ChiakiConnectInfo info_{};
    media::Decoder decoder_;

    // Serialises session start/stop against controller sends from the pad
    // thread. Without it, a disconnect could tear the session down while the
    // 250 Hz pad loop is inside chiaki_session_set_controller_state.
    std::mutex api_mutex_;

    std::string host_storage_;
    std::atomic<StreamState> state_{StreamState::Idle};
    mutable std::mutex mutex_;
    std::string message_;

    std::mutex frame_mutex_;
    std::condition_variable frame_cv_;
    // Decoded frames. Hard capacity is 8 in DecodeThreadMain; the presentation
    // policy trims to 2 (1 + emergency) long before that. Two different
    // budgets, not two different queues.
    std::deque<media::DecodedFrame> frames_;

    // Decode pipeline: encoded units in, decoded frames out.
    struct EncodedUnit {
        std::vector<uint8_t> bytes;
        // High-resolution enqueue time. GetTickCount64's ~10-16 ms granularity
        // made the encwait average/max look like timer noise.
        std::chrono::steady_clock::time_point enqueued_at{};
    };
    std::thread decode_thread_;
    std::mutex video_mutex_;
    std::condition_variable video_cv_;
    std::deque<EncodedUnit> video_queue_;
    // Reuse compressed-unit allocations after the decoder has copied the
    // access unit into FFmpeg. Kept under video_mutex_ with the queue.
    EncodedBufferPool encoded_pool_;
    // Drop oldest encoded units once this many are queued. Six frames is a
    // 100 ms backlog at 60 fps, fine for a primed buffer, too much for the
    // zero-buffer path where the point is to present the newest frame.
    std::size_t max_video_queue_ = 6;
    // Measured unique content rate for the stale/fresh drop classifier. The
    // console often runs a 30 fps game inside a 60 fps stream, so profile.fps
    // is not the source rate; ConsumeStats updates this from unique frames.
    std::atomic<int> measured_content_fps_{60};
    bool video_run_ = false;
    std::atomic<bool> session_live_{false};
    std::atomic<int> video_queue_drops_{0};
    std::atomic<int> stats_video_queue_drops_{0};
    std::atomic<int> video_queue_depth_{0};
    std::atomic<int> video_queue_peak_{0};
    std::atomic<int> idr_requests_{0};
    std::atomic<int> stats_idr_requests_{0};
    std::atomic<int> stats_stale_unique_drops_{0};
    std::atomic<int> stats_fresh_unique_drops_{0};
    std::atomic<int> stats_fec_failures_{0};
    std::atomic<int> stats_chiaki_idr_recoveries_{0};
    std::atomic<int> stats_recovered_frames_{0};
    std::atomic<int> decoded_queue_peak_{0};
    std::atomic<long long> stats_max_dropped_age_us_{0};
    std::atomic<int> stats_queue3_events_{0};
    std::atomic<int> stats_queue3_trims_{0};
    std::atomic<int> stats_queue3_fresh_drops_{0};
    std::atomic<int> stats_queue3_stale_drops_{0};
    std::atomic<int> stats_queue3_duplicate_drops_{0};
    std::atomic<int> queue_pressure_peak_{0};
    std::atomic<std::uint64_t> queue_pressure_seq_{0};
    std::atomic<long long> stats_encode_wait_us_{0};
    std::atomic<int> stats_encode_wait_count_{0};
    std::atomic<long long> stats_encode_wait_max_us_{0};
    std::atomic<std::uint64_t> last_video_packet_ms_{0};
    std::atomic<bool> idr_pending_{false};
    // Decode-thread only: last time a frame actually came out of the decoder.
    std::uint64_t last_decoded_output_ms_ = 0;
    std::uint64_t last_idr_request_ms_ = 0;
    // Decode-thread only. Doubles while the console has not answered an IDR
    // request yet, resets on the next decoded frame.
    std::uint32_t idr_interval_ms_ = 500;

    // adaptive jitter buffer
    std::atomic<int> buffer_target_{1};
    std::atomic<int> buffer_floor_{1};
    // Frame buffer 0 (ordered mode): stays at 0 on a clean link and only adds
    // frames when a burst would otherwise force a drop.
    std::atomic<int> ordered_target_{1};
    int ordered_emergency_ = 0;
    std::atomic<bool> ordered_mode_{false};
    std::atomic<int> buffer_drops_{0};
    std::atomic<int> duplicate_drops_total_{0};
    std::atomic<int> stats_duplicate_drops_{0};
    std::atomic<int> stats_unique_frames_{0};
    std::atomic<std::uint64_t> unique_drop_total_{0};
    std::atomic<std::uint64_t> unique_received_total_{0};
    std::atomic<std::uint64_t> unique_submitted_total_{0};
    std::atomic<std::uint64_t> unique_discarded_total_{0};
    std::atomic<long long> unique_interval_us_{0};
    // Decode thread only: previous unique frame's decoder-completion time.
    double last_unique_decoded_ms_ = -1.0;
    std::uint64_t decoded_frame_id_ = 0;
    bool primed_ = false;
    int last_queue_ = 0;
    double last_drought_ = -100.0;
    double last_recovery_ = 0.0;
    // Last time the queue had to drop a frame. A jittery link must not start
    // shrinking the buffer again a few seconds after every burst.
    double last_drop_ = -100.0;
    double last_ordered_drop_ = -100.0;
    double last_ordered_recovery_ = 0.0;

    // per-interval video telemetry
    std::atomic<int> stats_frames_{0};
    std::atomic<int> stats_lost_{0};
    std::atomic<long long> stats_decode_us_{0};
    std::atomic<int> stats_decode_count_{0};
    std::atomic<long long> stats_decode_max_us_{0};
    std::atomic<long long> stats_bytes_{0};
    std::atomic<long long> stats_arrival_us_{0};
    std::atomic<int> stats_arrival_count_{0};
    std::atomic<int> stats_arrival_outliers_{0};
    // Input-to-first-decoded-frame probe (see SendController / DecodeThreadMain).
    std::atomic<long long> input_change_us_{-1};
    std::atomic<long long> input_response_last_us_{-1};
    std::atomic<long long> input_response_sum_us_{0};
    std::atomic<int> input_response_count_{0};
    std::chrono::steady_clock::time_point last_decoded_at_{};
    bool have_last_decoded_ = false;
    std::chrono::steady_clock::time_point stats_started_{};

    std::atomic<int> frame_count_{0};
    std::chrono::steady_clock::time_point started_{};
    bool initialised_ = false;

    // controller input
    ChiakiControllerState controller_state_{};
    ChiakiOrientationTracker tracker_{};
    ChiakiAccelNewZero accel_zero_{};
    uint8_t touch_ids_[2] = {0xFF, 0xFF};
    bool touch_active_[2] = {false, false};
    std::atomic<bool> motion_enabled_{true};

    // console feedback
    mutable std::mutex feedback_mutex_;
    PadConsoleFeedback feedback_;
    uint8_t trigger_nibble_ = 0x00;
    uint8_t haptic_nibble_ = 0x00;
    std::atomic<uint32_t> feedback_version_{0};

    // haptics (separate 3 kHz stream)
    mutable std::mutex haptics_mutex_;
    uint16_t haptics_left_ = 0;
    uint16_t haptics_right_ = 0;
    std::atomic<uint32_t> haptics_seq_{0};
    uint32_t haptics_seen_ = 0;

    // audio
    std::atomic<audio::Engine*> audio_{nullptr};
    void* opus_ctx_ = nullptr;    // AVCodecContext*
    void* opus_frame_ = nullptr;  // AVFrame*
    void* swr_ = nullptr;         // SwrContext*
    std::vector<float> pcm_scratch_;
    std::atomic<int> audio_frames_{0};
};

}  // namespace brp::session
