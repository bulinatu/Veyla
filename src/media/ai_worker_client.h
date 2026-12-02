#pragma once

#include "media/ai_worker_ipc.h"
#include "media/decoder.h"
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
        bool fallback = false;
        int requested_multiplier = 2;
        int effective_multiplier = 2;
        int max_multiplier = 2;
        int generated = 0;
        int nr_child_pid = 0;
        int pipeline_mode = 0;
        std::string detail;
    };

    struct Output {
        std::uint64_t frame_id = 0;
        std::int32_t set = 0;
        std::int32_t generated = 0;
        std::int32_t kind = 0;
        bool nr_active = false;
        bool nr_processing = false;
        HANDLE handles[aiipc::kMaxGenerated + 1] = {};
        int handle_count = 0;
        float nr_ms = 0.0f;
        float sr_ms = 0.0f;
        float fg_ms = 0.0f;
        double received_ms = 0.0;
    };

    AiWorkerClient() = default;
    ~AiWorkerClient();

    AiWorkerClient(const AiWorkerClient&) = delete;
    AiWorkerClient& operator=(const AiWorkerClient&) = delete;

    bool Start(const Config& config, std::string& detail);
    void Stop();
    bool Submit(const DecodedFrame& frame, bool reset, std::string& detail);
    bool Poll(Output& output);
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
    std::uint64_t outputs() const { return outputs_; }

private:
    bool ReadMessage(aiipc::Message& message, DWORD timeout_ms, std::string& detail);
    bool WriteMessage(const aiipc::Message& message, std::string& detail);
    bool PeekMessage(aiipc::Message& message);
    void CloseHandles();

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
    int next_slot_ = 0;
    DWORD process_id_ = 0;
    bool active_ = false;
    bool failed_ = false;
    std::string error_;
    double last_submit_ms_ = 0.0;
    double startup_ms_ = 0.0;
    double started_ms_ = 0.0;
    std::uint64_t submitted_ = 0;
    std::uint64_t outputs_ = 0;
};

}  // namespace brp::media
