#pragma once

#include "app/app_host.h"
#include "app/runtime_settings.h"
#include "app/navigation.h"
#include "audio/audio_engine.h"
#include "core/models.h"
#include "core/fg_ownership.h"
#include "media/ai_worker_client.h"
#include "media/decoder.h"
#include "media/dx12_video.h"
#include "session/adaptive.h"
#include "overlay/overlay_window.h"
#include "platform/gamepad.h"
#include "platform/system_info.h"
#include "platform/wifi_info.h"
#include "shell/ui_bridge.h"
#include "ui/theme.h"
#include "ui/widgets.h"
#include "update/update_service.h"

#include <atomic>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace brp {
class Win32Window;
class Presenter;
namespace ui {
class Renderer;
}
namespace media {
class AmdFsr;
class AmdFsrFg;
class NvDlssFg;
class NvDlssSr;
class NvDlssnr;
class AsyncNeural;
class NvReflex;
}
}  // namespace brp

namespace brp::next {

enum class OverlayAction;
class SettingsControls;
class StreamingService;
class DlssFg;

class NextApp {
public:
    explicit NextApp(bool engine_mode = false, unsigned short bridge_port = 0);
    ~NextApp();

    int Run();

private:
    bool Init();
    void Resize();
    void ResizeStream();
    bool EnsureStreamSurface();
    brp::Win32Window* ActiveWindow() const;
    brp::Presenter* ActivePresenter() const;
    bool PresentVideoDx12();
    void ApplyTargetTo(brp::Presenter* presenter) const;
    void ApplyEnhance();
    void Frame();
    void Render();
    void RenderTitleBar(Widgets& widgets);
    void RenderSidebar(Widgets& widgets);
    void RenderHome(Widgets& widgets);
    void RenderConsole(Widgets& widgets);
    void RenderStreaming(Widgets& widgets);
    void RenderAi(Widgets& widgets);
    void RenderDisplay(Widgets& widgets);
    void RenderOverlay(Widgets& widgets);
    void RenderProfiles(Widgets& widgets);
    void RenderDiagnostics(Widgets& widgets);
    void RenderSettings(Widgets& widgets);
    void RenderAboutPage(Widgets& widgets);
    float PageHeader(Widgets& widgets, const wchar_t* eyebrow, const wchar_t* title,
                      const wchar_t* subtitle, const wchar_t* status = nullptr,
                      bool good = true);
    void PresentVideo();
    bool PullFrame(media::DecodedFrame& out);
    bool PullFrameRaw(media::DecodedFrame& out);
    void StartPadThread();
    void StopPadThread();
    // Development only (VEYLA_DEV_PAD): overlays a synthetic pad state for a
    // few seconds so the camera can be moved without touching the user's
    // controller. Never active in a normal launch.
    void SetPadOverride(float rx, float ry, std::uint32_t buttons, double seconds);
    void ApplyPadOverride(brp::PadState& state);
    void ToggleWatch(bool watching);
    bool OpenAudio();
    bool EnsureDlssSr(int input_width, int input_height);
    bool EnsureFsr(int input_width, int input_height);
    bool EnsureDlssFgDx12(int width, int height);
    bool EnsureFsrFg(int width, int height);
    void StopDlssFgDx12();
    // Reconnect path: retain the NGX feature and its device/queue, drop only
    // the stream-owned shared inputs and temporal history.
    void SuspendDlssFgDx12();
    void StopFsrFg();
    void LogGpuMemoryDetail(const char* tag);
    bool TickDlssFgDx12();
    bool EnsureDlssFg(int width, int height);
    void StopDlssFg();
    void RecordVideoShown();
    void ConnectStream();
    void DisconnectStream();
    // Called once when StreamingService reports a terminal failure that the
    // auto-reconnect loop will retry. Stops old audio/AI/surface state without
    // clearing the failure or setting user_disconnect_.
    void CleanupFailedStream();
    void SelectConsole(const ConsoleCandidate& candidate);
    void ApplyManualConsoleAddress(const std::string& address);
    void ClearManualConsoleAddress();
    void SyncConsoleSettingsFromProfile();
    void ResetConnectionIntent();
    void ToggleBorderlessFullscreen();
    void ApplyPresenterTarget();
    void BuildOverlayView();
    void HandleOverlayAction(OverlayAction action);
    void SetOverlayControl(bool open);
    void ApplySelectedProfile();
    void StartBenchmark();
    void TickBenchmark();
    void WriteBenchReport();
    void WriteSessionReport();

    float ContentX() const;
    float ContentWidth() const;
    float SidebarWidth() const;
    int RefreshHz() const;
    // DLSS-G cannot present more frames than the panel can scan out. A 60 fps
    // source on a 240 Hz panel caps at 4x; 30 fps caps at 6x. Anything above
    // the cap is wasted work that only adds queueing delay.
    int FgMultiplierCapFor(const AppSettings& settings, double content_fps = 0.0,
                           bool use_worker_status = true) const;
    int FgMultiplierCap() const;
    int EffectiveFgMultiplierFor(const AppSettings& settings,
                                 double content_fps = 0.0,
                                 bool live = false) const;
    int EffectiveFgMultiplier() const;
    int OutputFpsNow() const;
    void UpdateAutoFgMultiplier();
    void UpdateAdaptiveFgMultiplier();
    bool Apply();
    void RefreshProfiles();
    void Toast(const std::wstring& text, bool error = false);
    // Operation result for the bridge shell. `kind` is info, success or error;
    // `action` lets the Rust toast offer the next step (currently "pairing").
    void Notify(std::string text, const char* kind, std::string action = {});
    void ProbeIfNeeded(double now);
    void HandlePinInput();
    static LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wparam, LPARAM lparam);
    bool ShouldCaptureEsc() const;
    std::wstring ClipboardText() const;
    std::wstring W(const std::string& text) const;
    std::wstring Summary(const Profile& profile) const;
    std::wstring ProfileWarning(const Profile& profile) const;

    std::unique_ptr<brp::Win32Window> window_;
    std::unique_ptr<brp::Presenter> presenter_;
    // Shared decode/present device. When it exists, d3d11va decodes on it and
    // the stream presenter samples the video-processor output in place.
    ID3D11Device* decode_device_ = nullptr;
    ID3D11DeviceContext* decode_context_ = nullptr;
    bool CreateDecodeDevice();
    bool NeedsCpuPixels() const;
    bool AiWorkerGpuInputWanted() const;
    void ApplyReflex();
    std::unique_ptr<brp::Win32Window> stream_window_;
    std::unique_ptr<brp::Presenter> stream_presenter_;
    std::unique_ptr<brp::Dx12Video> stream_dx12_;
    std::unique_ptr<brp::ui::Renderer> renderer_;
    std::unique_ptr<AppHost> host_;
    std::shared_ptr<StreamingService> streaming_;
    AppPaths paths_;
    SystemInfo system_;
    AppSettings settings_;
    NavigationModel navigation_;
    std::vector<Profile> profiles_;

    int settings_category_ = 0;
    int ai_tab_ = 0;
    int selected_profile_ = -1;
    bool collapsed_ = false;
    std::string pin_;
    bool pin_focus_ = false;
    float scale_ = 1.0f;
    float logical_width_ = 1600.0f;
    float logical_height_ = 900.0f;
    double now_ = 0.0;
    double last_frame_ = 0.0;
    double last_probe_ = -1.0;
    double started_ = 0.0;
    std::wstring toast_text_;
    bool toast_error_ = false;
    double toast_until_ = 0.0;
    // One UI-facing operation result channel. The sequence is the ordering
    // key; the shell shows each result exactly once and never treats a stale
    // service message as a new success.
    std::uint64_t notice_seq_ = 0;
    std::string notice_kind_ = "info";
    std::string notice_text_;
    std::string notice_action_;
    std::chrono::steady_clock::time_point notice_at_{};
    std::string last_apply_error_;
    std::uint64_t ui_frames_ = 0;

    brp::audio::Engine audio_;
    brp::Gamepad pad_;
    std::thread pad_thread_;
    std::atomic<bool> pad_run_{false};
    std::atomic<int> haptic_strength_{3};
    std::atomic<int> pad_rate_hz_{250};
    std::mutex pad_override_mutex_;
    float pad_override_rx_ = 0.0f;
    float pad_override_ry_ = 0.0f;
    std::uint32_t pad_override_buttons_ = 0;
    double pad_override_until_ = -1.0;
    media::DecodedFrame video_frame_;
    bool have_frame_ = false;
    int source_frame_w_ = 0;
    int source_frame_h_ = 0;
    double video_phase_ = 0.0;
    // Playout clock trim: the consumer follows the producer's real rate. A
    // proportional-integral loop on the decoded queue depth keeps it at target.
    double playout_trim_ = 0.0;
    double playout_integral_ = 0.0;
    double clock_drift_smoothed_ = 0.0;
    bool clock_drift_init_ = false;
    double clock_drift_unique_smoothed_ = 0.0;
    bool clock_drift_unique_init_ = false;
    double playout_error_since_ = -1.0;
    double playout_clock_ = -1.0;
    int playout_depth_ = 0;
    double probe_age_sum_ = 0.0;
    double probe_age_max_ = 0.0;
    int probe_age_n_ = 0;
    double probe_wait_ms_ = 0.0;
    double probe_frame_ms_ = 0.0;
    double content_fps_ = 0.0;
    double last_age_ms_ = 0.0;
    int content_unique_ = 0;
    double content_window_ = -1.0;
    bool watching_ = false;
    bool quit_ = false;
    bool watch_on_connect_ = false;
    bool watch_fullscreen_ = false;
    double esc_at_ = -1.0;
    bool disconnect_armed_ = false;
    HHOOK keyboard_hook_ = nullptr;
    std::wstring audio_note_;
    std::unique_ptr<brp::media::NvDlssSr> dlss_sr_;
    std::unique_ptr<brp::media::AmdFsr> fsr_;
    bool fsr_ready_ = false;
    bool fsr_failed_ = false;
    int fsr_in_w_ = 0;
    int fsr_in_h_ = 0;
    int fsr_out_w_ = 0;
    int fsr_out_h_ = 0;
    int fsr_quality_ = -1;
    std::string fsr_provider_;
    // Separate AMD frame-generation pipeline. It never shares NGX state with
    // the NVIDIA DLSS-G object; the pacer only consumes the shared handles.
    std::unique_ptr<brp::media::AmdFsrFg> fsr_fg_dx12_;
    bool fsr_fg_failed_ = false;
    int fsr_fg_w_ = 0;
    int fsr_fg_h_ = 0;
    bool fsr_fg_reset_ = true;
    std::unique_ptr<brp::media::NvDlssFg> dlss_fg_dx12_;
    bool fg_dx12_failed_ = false;
    int fg_dx12_w_ = 0;
    // 0 = Auto in the settings file. Auto runs 4x on 30 fps content (120 fps)
    // and 2x on 60 fps content (120 fps), so the panel rate is the same while
    // 30 fps content gets the extra generated frames it needs.
    int auto_fg_multiplier_ = 2;
    int auto_fg_candidate_ = 0;
    double auto_fg_candidate_since_ = -1.0;
    // Adaptive ceiling for an explicit multiplier. Kept separate from the
    // content-driven auto multiplier so a user's requested maximum is never
    // silently raised beyond what the session can sustain.
    int adaptive_fg_multiplier_ = 0;
    int adaptive_fg_requested_ = 0;
    double adaptive_fg_last_check_ = 0.0;
    double adaptive_fg_last_change_ = 0.0;
    unsigned long long adaptive_fg_misses_seen_ = 0;
    int adaptive_fg_bad_windows_ = 0;
    int adaptive_fg_good_windows_ = 0;
    int fg_dx12_h_ = 0;
    bool fg_dx12_reset_ = true;
    struct FrameStage {
        std::uint64_t id = 0;
        double source_ms = 0.0;
        double decoded_ms = 0.0;
        double pull_ms = 0.0;
        double nr_ms = 0.0;
        double sr_ms = 0.0;
        double fg_ms = 0.0;
        double ready_ms = 0.0;
        int slots = 2;
    };
    FrameStage stage_;
    struct FgPending {
        HANDLE shared = nullptr;
        bool generated = false;
        double due = 0.0;
        int set = 0;
        std::uint64_t pair = 0;
        double queued_at = 0.0;
        // Correlated source/process evidence for this pair.
        std::uint64_t frame_id = 0;
        double decoded_ms = 0.0;
        double source_ms = 0.0;
        double ready_ms = 0.0;
        double nr_ms = 0.0;
        double sr_ms = 0.0;
        double fg_ms = 0.0;
        double interval_ms = 0.0;
        int slots = 2;
        bool worker_pair = false;
    };
    std::deque<FgPending> fg_pending_;
    // Worker output sets acquired by the engine and not yet Consume()d.
    FgOwnershipLedger worker_outputs_;
    HANDLE fg_timer_ = nullptr;
    std::uint64_t fg_pair_seq_ = 0;
    int fg_pairs_submitted_ = 0;
    int fg_pairs_completed_ = 0;
    int fg_pairs_aborted_ = 0;
    int fg_generated_drops_ = 0;
    int fg_generated_late_skips_ = 0;
    int fg_real_drops_ = 0;
    double last_fg_unique_decoded_ms_ = -1.0;
    double last_fg_unique_interval_ms_ = 0.0;
    double last_fg_interval_ms_ = 0.0;
    double last_fg_content_fps_ = 0.0;
    session::FgBurstRate fg_burst_rate_;
    std::unique_ptr<brp::media::NvReflex> reflex_;
    int reflex_applied_ = -1;
    bool reflex_failed_ = false;
    void* reflex_device_ = nullptr;
    bool dlss_ready_ = false;
    bool dlss_failed_ = false;
    int dlss_process_failures_ = 0;
    int dlss_in_w_ = 0;
    int dlss_in_h_ = 0;
    std::vector<std::uint8_t> sr_scaled_;
    std::vector<std::uint16_t> sr_scale_temp_;
    std::unique_ptr<DlssFg> dlss_fg_;
    std::unique_ptr<brp::media::NvDlssnr> dlssnr_;
    bool nr_ready_ = false;
    bool nr_failed_ = false;
    int nr_w_ = 0;
    int nr_h_ = 0;
    double nr_ms_ = 0.0;
    // Reused output vector for the synchronous NR worker. Swapping it with the
    // pooled decoded buffer avoids a second 8 MB allocation per frame without
    // aliasing the input on a failed pending collection.
    std::vector<std::uint8_t> nr_scratch_;
    // Pool token travels with the pooled vector through the NR scratch swap.
    std::shared_ptr<brp::media::CpuFramePool> nr_scratch_pool_;
    bool EnsureNr(int width, int height);
    void StopNr();
    void EnhanceNeural(media::DecodedFrame& frame);
    bool NeuralInWorkerWanted() const;
    // Disposable per-session AI process. The in-process path remains the
    // fallback when the worker is unavailable or dies.
    bool StartAiWorker(int input_width, int input_height);
    bool RestartAiWorker();
    void StopAiWorker();
    bool PollAiWorker();
    void SubmitAiWorker(const media::DecodedFrame& frame);
    void PrefetchAiWorker();
    bool AiWorkerEnabled() const;
    std::unique_ptr<brp::media::AiWorkerClient> ai_worker_;
    bool ai_worker_active_ = false;
    bool ai_worker_failed_ = false;
    bool ai_worker_notice_shown_ = false;
    bool ai_worker_pending_ = false;
    bool ai_worker_sr_only_ = false;
    bool ai_worker_fsr_ = false;
    bool ai_worker_need_reset_ = true;
    // A single retired decoder ring must not disable the zero-copy path for
    // the whole session. Consecutive failures within a short window do.
    int ai_worker_gpu_failures_ = 0;
    double ai_worker_gpu_failure_at_ = 0.0;
    double ai_worker_deadline_at_ = -1.0;
    double ai_worker_submit_steady_ms_ = 0.0;
    double ai_worker_last_delivery_ms_ = 0.0;
    double ai_worker_output_ready_s_ = 0.0;
    brp::diag::Histogram ai_worker_delivery_;
    std::uint64_t ai_worker_session_ = 0;
    std::uint64_t ai_worker_frame_id_ = 0;
    std::uint64_t ai_worker_last_output_frame_id_ = 0;
    int ai_worker_output_w_ = 0;
    int ai_worker_output_h_ = 0;
    int ai_worker_pending_set_ = -1;
    int ai_worker_pending_kind_ = 0;
    media::AiWorkerClient::Output ai_worker_output_{};
    bool ai_worker_have_output_ = false;
    bool NrAsyncEnabled() const;
    double NrAsyncDeadlineSec() const;
    std::unique_ptr<brp::media::AsyncNeural> nr_async_;
    bool nr_awaiting_ = false;
    double nr_deadline_at_ = -1.0;
    double nr_async_started_ = 0.0;
    std::uint64_t nr_frame_id_ = 0;
    unsigned long long nr_late_skips_ = 0;
    unsigned long long nr_stale_results_ = 0;
    // Frame buffer 0 is the explicit lowest-latency mode; 1+ keeps vsync.
    bool PresentVsync() const;
    bool dlss_fg_failed_ = false;
    bool fg_covering_ = false;
    int fg_actual_mult_ = 0;
    double fg_fps_ = 0.0;
    unsigned long long fg_dropped_ = 0;
    // Engine mode: no legacy shell window, commands from the Rust shell over
    // the named pipe. The stream window and the in-game overlay stay here.
    bool engine_mode_ = false;
    unsigned short bridge_port_ = 0;
    UiBridge bridge_;
    UpdateService update_;
    UpdatePhase last_update_phase_ = UpdatePhase::Idle;
    // Link type of the default route, refreshed every few seconds: Wi-Fi needs
    // a much lower bitrate than Ethernet before it starts queuing packets.
    std::string link_type_ = "unknown";
    int link_ticks_ = 39;  // compute on the first status publish
    int stats_ticks_ = 0;  // presentation stats line every ~5 s at Debug
    int cpu_stats_ticks_ = 0;  // CPU frame ownership line every ~1 s at Debug
    int gpu_mem_ticks_ = 0;    // idle VRAM probe every ~5 s
    int latency_ticks_ = 0;
    double fg_process_ms_sum_ = 0.0;
    double fg_motion_ms_sum_ = 0.0;
    double fg_timing_start_ = 0.0;
    int fg_timing_samples_ = 0;
    double motion_shift_sum_ = 0.0;
    double motion_shift_max_ = 0.0;
    int motion_bad_ = 0;
    int motion_samples_ = 0;
    int motion_fast_hold_ = 0;
    int motion_slow_hold_ = 0;
    int fg_due_presented_ = 0;
    int fg_due_late_ = 0;
    double fg_schedule_base_ = -1.0;
    bool fg_anchor_pending_ = false;
    double output_due_ = -1.0;
    bool fg_queued_new_ = false;
    int capture_seq_remaining_ = 0;
    int capture_seq_index_ = 0;
    double stream_source_fps_ = 0.0;
    double stream_unique_fps_ = 0.0;
    std::uint64_t last_unique_drops_ = 0;
    double drop_boost_until_ = -1.0;
    WifiInfo wifi_;        // latest WLAN association, refreshed by the pad thread
    std::mutex wifi_mutex_;
    // Global screen-space motion for DLSS-G, estimated from consecutive frames.
    std::vector<std::uint8_t> motion_low_;
    std::vector<std::uint8_t> motion_prev_;
    int motion_w_ = 0;
    int motion_h_ = 0;
    void UpdateGlobalMotion(int width, int height, int out_width, int out_height,
                            bool apply_vector, float* motion_out_x = nullptr,
                            float* motion_out_y = nullptr);
    std::atomic<int> ping_ms_{-1};  // ICMP RTT to the console, every ~5 s
    double bridge_status_at_ = -1.0;
    bool publish_devices_ = false;
    bool overlay_pause_fg_ = false;
    bool publish_profiles_ = false;
    void PublishProfiles();
    void ApplyProfileById(const std::string& id);
    void SaveProfileByName(const std::string& name);
    void DeleteProfileById(const std::string& id);
    void HandleBridgeCommand(const std::string& command);
    void PublishBridgeStatus();
    void PublishDevices();
    void PublishConsoles();
    std::string consoles_sig_;
    void ReloadSettingsFromDisk();
    OverlayWindow overlay_;
    double last_overlay_update_ = -1.0;
    bool overlay_control_ = false;
    int overlay_tab_ = 0;
    std::wstring overlay_status_;
    bool overlay_status_error_ = false;
    ApplyScope last_apply_scope_ = ApplyScope::Immediate;
    bool stream_restart_pending_ = false;

    std::atomic<int> display_shown_{0};
    RollingStats video_intervals_{512};
    RollingStats present_intervals_{512};
    RollingStats frame_age_{512};
    unsigned long long present_lost_ = 0;
    double last_present_end_ = -1.0;
    RollingStats loop_intervals_{512};
    double last_video_shown_at_ = -1.0;
    double cadence_p50_ = 0.0;
    double cadence_p99_ = 0.0;
    double loop_p99_ = 0.0;
    unsigned long long refresh_holds_seen_ = 0;
    unsigned long long refresh_holds_rate_ = 0;
    unsigned present_refresh_seen_ = 0;
    double present_refresh_hz_ = 0.0;
    unsigned last_source_refresh_ = 0;
    std::array<unsigned, 32> hold_counts_{};
    std::array<unsigned, 32> hold_seen_{};
    unsigned hold_total_ = 0;
    bool content_changed_ = false;
    // Set when a frame (or a fresh background after a resize) was drawn into
    // the stream backbuffer. Present() is skipped otherwise: with the vblank
    // gate gone, presenting an untouched backbuffer with a flip chain would
    // show the frame from two presents ago.
    bool present_frame_ = false;
    bool redraw_needed_ = false;
    double stats_at_ = -1.0;
    double sr_cpu_ms_ = 0.0;
    int display_shown_last_ = 0;
    int display_rate_ = 0;
    bool user_disconnect_ = false;
    bool connect_requested_ = false;
    // Message sequence of the last terminal failure for which session-owned
    // resources were cleaned. Prevents repeated cleanup/toasts while the failed
    // snapshot remains visible during the reconnect delay.
    std::uint64_t handled_failure_seq_ = 0;
    double reconnect_at_ = -1.0;
    int reconnect_attempts_ = 0;
    int applied_render_target_ = -1;
    bool render_target_failed_ = false;

    // Phase 1.3 frame-delivery correlation. The ring is written only on the
    // presentation thread, and only when the decoded queue reaches 3 frames.
    struct QueueDiagEvent {
        session::QueuePressureSample sample;
        double wait_gpu_ms = 0.0;
        double present_ms = 0.0;
        double fg_process_ms = 0.0;
        double nr_ms = 0.0;
        double prep_ms = 0.0;
        double pull_gap_ms = 0.0;
        double loop_wait_ms = 0.0;
        double fg_due_wait_ms = 0.0;
        int fg_queue = 0;
        int backbuffer = -1;
        int buffer_setting = 0;
        int presenter_state = 0;
    };
    static constexpr int kQueueDiagCapacity = 64;
    std::array<QueueDiagEvent, kQueueDiagCapacity> queue_diag_{};
    QueueDiagEvent last_fresh_diag_{};
    bool have_fresh_diag_ = false;
    int queue_diag_head_ = 0;
    std::uint64_t queue_diag_total_ = 0;
    std::uint64_t queue_diag_seen_ = 0;
    std::uint64_t queue_diag_fresh_total_ = 0;
    std::uint64_t queue_diag_fresh_seen_ = 0;
    int queue_diag_peak_ = 0;
    double last_pull_qpc_ms_ = 0.0;
    double last_pull_gap_ms_ = 0.0;
    double last_loop_wait_ms_ = 0.0;
    double last_fg_due_wait_ms_ = 0.0;
    void RecordQueuePressure(const session::QueuePressureSample& sample);
    // 1 Hz aggregate. No per-frame disk write.
    void LogFrameDelivery(double span);
    brp::diag::Histogram stream_frame_wait_;
    brp::diag::Histogram fg_due_wait_;
    brp::diag::Histogram fg_process_diag_;
    brp::diag::Histogram fg_pair_late_;
    brp::diag::Histogram loop_wait_;
    brp::diag::Histogram nr_process_;
    brp::diag::Histogram prep_;
    brp::diag::Histogram source_interval_diag_;
    brp::diag::Histogram fg_gate_wait_;
    brp::diag::Histogram fg_ready_late_;
    brp::diag::Histogram fg_frame_age_;
    brp::diag::Histogram fg_stage_nr_;
    brp::diag::Histogram fg_stage_sr_;
    brp::diag::Histogram fg_stage_fg_;
    double nr_last_ms_ = 0.0;
    double prep_last_ms_ = 0.0;
    int fg_queue_max_ = 0;
    unsigned long long fg_deadline_misses_ = 0;
    unsigned long long fg_late_nr_ = 0;
    unsigned long long fg_late_fg_ = 0;
    unsigned long long fg_late_sr_ = 0;
    unsigned long long fg_late_submit_ = 0;
    unsigned long long fg_late_scheduler_ = 0;
    unsigned long long fg_late_source_ = 0;
    unsigned long long fg_gate_blocks_ = 0;
    unsigned long long fg_pairs_dropped_ = 0;
    int presenter_state_ = 0;  // 0 none, 1 frame wait, 2 FG timer, 3 present, 4 idle

    struct BenchResult {
        int requested_fps = 0;
        int target = 0;
        bool ok = false;
        double source_fps = 0.0;
        double shown_fps = 0.0;
        double decode_ms = 0.0;
        double loss_percent = 0.0;
        double ui_p50 = 0.0;
        double ui_p95 = 0.0;
        double ui_p99 = 0.0;
        std::uint64_t generated = 0;
    };
    bool bench_active_ = false;
    bool bench_exit_ = false;
    int bench_case_ = 0;
    int bench_phase_ = 0;
    double bench_at_ = 0.0;
    std::uint64_t bench_shown_start_ = 0;
    double bench_source_sum_ = 0.0;
    double bench_decode_sum_ = 0.0;
    int bench_samples_ = 0;
    std::vector<BenchResult> bench_results_;
    AppSettings bench_saved_;
};

}  // namespace brp::next
