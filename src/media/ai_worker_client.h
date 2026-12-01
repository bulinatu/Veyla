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
        std::wstring fsr_dir;
        std::wstring log_dir;
        std::uint64_t session = 0;
    };

    struct Output {
        std::uint64_t frame_id = 0;
        std::int32_t set = 0;
        std::int32_t generated = 0;
        std::int32_t kind = 0;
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
