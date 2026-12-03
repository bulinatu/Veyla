#pragma once

#include "media/ai_worker_ipc.h"
#include "media/decoder.h"
#include "media/gpu_frame_lease.h"
#include "media/nv_dlssnr.h"

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace brp::media {

// Main-process owner of the disposable AI worker. One instance per Remote Play
// session. The worker owns NGX/FSR/NR, its GPU allocations and its output
// handles; the main process only submits frames and presents the duplicated
// shared textures. A failed or late worker falls back to the existing
// in-process path via the caller.
class AiWorkerClient {
public:
    struct Config {
        int input_w = 0;
        int input_h = 0;
        int sr_in_w = 0;
        int sr_in_h = 0;
        int sr_out_w = 0;
        int sr_out_h = 0;
        int preset = 11;
        int quality = 2;
        int fg_multiplier = 2;
        bool frame_generation = false;
        bool neural_render = false;
        // The proxy must be mapped by the worker itself, before NGX init. The
        // main process no longer maps it in production.
        bool sm86_proxy = false;
        // Pass the decoder's shared RGBA texture and producer fence directly to
        // the worker. The worker still falls back to the CPU shared-memory path
        // when the frame has no GPU lease.
        bool gpu_input = false;
        bool use_fsr = false;
        int fsr_quality = 2;
        int fsr_variant = 0;
        float fsr_sharpness = 0.3f;
        int nr_style = 2;
        int nr_passes = 1;
        float nr_intensity = 1.0f;
        float nr_tone = 1.0f;
        float nr_structure = 0.5f;
        float nr_skin = 0.75f;
        float nr_work_scale = 1.0f;
        std::wstring worker_exe;
        std::wstring ngx_dir;
        std::wstring nr_dir;
        std::wstring dlssg_dir;
        std::wstring fg_proxy_dir;
        std::wstring fsr_dir;
        std::wstring log_dir;
        std::uint64_t session = 0;
    };

    // Worker-authoritative state from Ready. The shell must not infer any of
    // these from DLL presence or from its own process.
    struct Status {
        bool worker_ready = false;
        bool sr_active = false;
        bool dlaa_active = false;
        bool dlssg_active = false;
        bool mfg_active = false;
        bool proxy_present = false;
        bool proxy_mapped = false;
        bool proxy_ready = false;
        bool proxy_error = false;
        bool nr_runtime_present = false;
        bool nr_runtime_valid = false;
        bool nr_initialized = false;
        bool nr_active = false;
        bool nr_processing = false;
        bool nr_error = false;
        bool fsr_active = false;
        bool gpu_input = false;
        bool fallback = false;
        int requested_multiplier = 2;
        // Effective/active values are worker-confirmed. They stay unchanged
        // until a Ready, Status, or Pair message from the worker confirms them.
        int effective_multiplier = 2;
        int max_multiplier = 2;
        int active_multiplier = 0;
        int generated = 0;
        int nr_child_pid = 0;
        int pipeline_mode = 0;
        int fallback_flags = 0;
        int status_reason = 0;
        std::uint64_t status_seq = aiipc::kUnavailableU64;
        std::uint64_t qpc_status = aiipc::kUnavailableU64;
        std::uint16_t protocol_revision = 0;
        std::uint16_t capabilities = 0;
        bool effective_confirmed = false;
        bool status_confirmed = false;
        std::string detail;
    };

    struct Output {
        std::uint64_t frame_id = 0;
        std::uint64_t pair_id = aiipc::kUnavailableU64;
        std::uint64_t output_seq = aiipc::kUnavailableU64;
        std::uint64_t source_session = aiipc::kUnavailableU64;
        std::int32_t set = 0;
        std::int32_t generated = 0;
        std::int32_t generated_index = aiipc::kUnavailableI32;
        std::int32_t kind = 0;
        bool nr_active = false;
        bool nr_processing = false;
        HANDLE handles[aiipc::kMaxGenerated + 1] = {};
        int handle_count = 0;
        float nr_ms = 0.0f;
        float sr_ms = 0.0f;
        float fg_ms = 0.0f;
        double received_ms = 0.0;
        std::uint64_t qpc_submit = aiipc::kUnavailableU64;
        std::uint64_t qpc_worker_receive = aiipc::kUnavailableU64;
        std::uint64_t qpc_worker_result = aiipc::kUnavailableU64;
        std::uint64_t qpc_engine_receive = aiipc::kUnavailableU64;
        std::uint16_t protocol_revision = 0;
        std::uint16_t capabilities = 0;
        bool correlation_valid = false;
        bool status_valid = false;
        int requested_multiplier = 0;
        int effective_multiplier = 0;
        int max_multiplier = 0;
        int active_multiplier = 0;
        int fallback_flags = 0;
    };

    AiWorkerClient() = default;
    ~AiWorkerClient();

    AiWorkerClient(const AiWorkerClient&) = delete;
    AiWorkerClient& operator=(const AiWorkerClient&) = delete;

    bool Start(const Config& config, std::string& detail);
    void Stop();
    // Immediate teardown for a hung worker. Never waits for the normal 3 s
    // graceful shutdown; used by the presentation-thread deadline path.
    void Kill();
    bool Submit(const DecodedFrame& frame, bool reset, std::string& detail);
    // Runtime downgrade without restarting the worker. The next frames must
    // carry CPU pixels (the engine switches the decoder back).
    void SetGpuInputEnabled(bool enabled) { config_.gpu_input = enabled; }
    // Live adaptive multiplier: the next Frame message carries this value and
    // the worker updates its existing DLSS-G feature in place.
    void SetFgMultiplier(int multiplier) {
        config_.fg_multiplier = multiplier < 2 ? 2 : (multiplier > 6 ? 6 : multiplier);
        // This is only the engine's request. The effective/active multiplier
        // remains the last worker-confirmed value until Status/Pair arrives.
        status_.requested_multiplier = config_.fg_multiplier;
    }
    bool Poll(Output& output);
    // A worker-side GPU-input failure is frame-scoped: the worker stays alive
    // and the engine can retry the next frame (or downgrade after a run of
    // failures). Returns true once for each reported frame.
    bool ConsumeGpuError(std::uint64_t& frame_id);
    void Consume(std::int32_t set, std::int32_t kind);
    bool alive() const;
    DWORD worker_pid() const { return process_id_; }
    std::uint64_t session() const { return config_.session; }
    const std::string& error() const { return error_; }
    const Status& status() const { return status_; }
    const Config& config() const { return config_; }
    double last_submit_ms() const { return last_submit_ms_; }
    double startup_ms() const { return startup_ms_; }
    std::uint64_t submitted() const { return submitted_; }
    std::uint64_t gpu_submitted() const { return gpu_submitted_; }
    std::uint64_t outputs() const { return outputs_; }

private:
    bool ReadMessage(aiipc::Message& message, DWORD timeout_ms, std::string& detail);
    bool WriteMessage(const aiipc::Message& message, std::string& detail);
    bool PeekMessage(aiipc::Message& message);
    void CloseHandles();
    void ReleaseInputLease(std::uint64_t frame_id);

    Config config_{};
    Status status_{};
    HANDLE process_ = nullptr;
    HANDLE job_ = nullptr;
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    HANDLE mapping_ = nullptr;
    aiipc::ShmHeader* shm_ = nullptr;
    std::size_t shm_bytes_ = 0;
    std::uint64_t duplicated_handles_[aiipc::kMaxHandles] = {};
    HANDLE handles_[aiipc::kMaxHandles] = {};
    // Decoder slots stay leased until the worker has finished the matching
    // source frame; otherwise the decoder may reuse the texture while the GPU
    // copy/NGX evaluation is still reading it.
    std::shared_ptr<GpuFrameLease> input_leases_[aiipc::kInputSlots];
    std::uint64_t input_lease_frame_[aiipc::kInputSlots] = {};
    int next_slot_ = 0;
    DWORD process_id_ = 0;
    bool active_ = false;
    bool failed_ = false;
    std::string error_;
    bool gpu_error_pending_ = false;
    std::uint64_t gpu_error_frame_ = 0;
    bool correlation_enabled_ = false;
    bool status_enabled_ = false;
    std::uint64_t last_status_seq_ = 0;
    double last_submit_ms_ = 0.0;
    double startup_ms_ = 0.0;
    double started_ms_ = 0.0;
    std::uint64_t submitted_ = 0;
    std::uint64_t gpu_submitted_ = 0;
    std::uint64_t outputs_ = 0;
};

}  // namespace brp::media
