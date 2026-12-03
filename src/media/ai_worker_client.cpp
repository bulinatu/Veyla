#include "media/ai_worker_client.h"

#include "diagnostics/frame_telemetry.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

namespace brp::media {
namespace {

std::atomic<std::uint64_t> g_instance{0};

double NowMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::wstring Quote(const std::wstring& value) {
    return L"\"" + value + L"\"";
}

void LogFix(const char* fix, const char* status, std::uint64_t session,
            unsigned long pid, const std::string& detail = {}) {
    std::fprintf(stderr,
                 "[VEYLA_FIX][%s] status=%s session=%llu pid=%lu%s%s\n", fix,
                 status, static_cast<unsigned long long>(session), pid,
                 detail.empty() ? "" : " detail=", detail.c_str());
}

}  // namespace

AiWorkerClient::~AiWorkerClient() {
    Stop();
}

bool AiWorkerClient::Start(const Config& config, std::string& detail) {
    Stop();
    config_ = config;
    error_.clear();
    status_ = {};
    correlation_enabled_ = false;
    status_enabled_ = false;
    last_status_seq_ = 0;
    failed_ = false;
    submitted_ = 0;
    gpu_submitted_ = 0;
    outputs_ = 0;
    last_submit_ms_ = 0.0;
    startup_ms_ = 0.0;
    if (config_.worker_exe.empty() || config_.input_w <= 0 || config_.input_h <= 0 ||
        config_.sr_out_w <= 0 || config_.sr_out_h <= 0) {
        detail = "AI worker configuration is incomplete";
        failed_ = true;
        return false;
    }
    const std::size_t slot_bytes =
        static_cast<std::size_t>(config_.input_w) * config_.input_h * 4u;
    shm_bytes_ = sizeof(aiipc::ShmHeader) + aiipc::kInputSlots * slot_bytes;
    const std::wstring base =
        L"VeylaAI-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
        std::to_wstring(config_.session) + L"-" +
        std::to_wstring(g_instance.fetch_add(1));
    const std::wstring pipe_name = L"\\\\.\\pipe\\" + base;
    const std::wstring shm_name = L"Local\\" + base;

    mapping_ = ::CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        static_cast<DWORD>(shm_bytes_ >> 32), static_cast<DWORD>(shm_bytes_ & 0xFFFFFFFFu),
        shm_name.c_str());
    if (!mapping_) {
        detail = "cannot create AI shared memory";
        failed_ = true;
        LogFix("AI_WORKER_001", "failed", config_.session, 0, detail);
        Stop();
        return false;
    }
    shm_ = static_cast<aiipc::ShmHeader*>(
        ::MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, shm_bytes_));
    if (!shm_) {
        detail = "cannot map AI shared memory";
        failed_ = true;
        LogFix("AI_WORKER_001", "failed", config_.session, 0, detail);
        Stop();
        return false;
    }
    shm_->magic = aiipc::kShmMagic;
    shm_->slots = aiipc::kInputSlots;
    shm_->slot_bytes = static_cast<std::uint32_t>(slot_bytes);
    shm_->reserved = 0;

    job_ = ::CreateJobObjectW(nullptr, nullptr);
    if (job_) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        ::SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits,
                                  sizeof(limits));
    }

    if (!config_.log_dir.empty()) {
        // Keep the diagnostic directory bounded: per-session worker logs are
        // useful, but an unlimited pile of them is not.
        std::error_code prune_ec;
        std::vector<std::filesystem::path> logs;
        for (const auto& entry :
             std::filesystem::directory_iterator(config_.log_dir, prune_ec)) {
            if (prune_ec) {
                break;
            }
            const std::wstring name = entry.path().filename().wstring();
            if (name.rfind(L"ai-worker-", 0) == 0 && entry.path().extension() == L".log") {
                logs.push_back(entry.path());
            }
        }
        std::sort(logs.begin(), logs.end(),
                  [](const auto& a, const auto& b) {
                      std::error_code ec_a;
                      std::error_code ec_b;
                      return std::filesystem::last_write_time(a, ec_a) <
                             std::filesystem::last_write_time(b, ec_b);
                  });
        int pruned = 0;
        while (logs.size() > 10) {
            std::error_code remove_ec;
            std::filesystem::remove(logs.front(), remove_ec);
            logs.erase(logs.begin());
            ++pruned;
        }
        if (pruned > 0) {
            LogFix("AI_WORKER_009", "logs_pruned", config_.session, 0,
                   "removed=" + std::to_string(pruned));
        }
    }
    const std::wstring log_path =
        config_.log_dir.empty()
            ? std::wstring()
            : (std::filesystem::path(config_.log_dir) /
               (L"ai-worker-" + std::to_wstring(config_.session) + L".log"))
                  .wstring();
    std::wstring command = Quote(config_.worker_exe) + L" --pipe " + Quote(pipe_name) +
                           L" --shm " + Quote(shm_name) + L" --main-pid " +
                           std::to_wstring(::GetCurrentProcessId()) + L" --session " +
                           std::to_wstring(config_.session) + L" --ngx-dir " +
                           Quote(config_.ngx_dir) + L" --nr-dir " +
                           Quote(config_.nr_dir) + L" --dlssg-dir " +
                           Quote(config_.dlssg_dir) + L" --fg-proxy-dir " +
                           Quote(config_.fg_proxy_dir) + L" --sm86-proxy " +
                           std::to_wstring(config_.sm86_proxy ? 1 : 0) +
                           L" --fg-multiplier " +
                           std::to_wstring(std::clamp(config_.fg_multiplier, 2, 6)) +
                           L" --fsr-dir " + Quote(config_.fsr_dir);
    if (!log_path.empty()) {
        command += L" --log " + Quote(log_path);
    }
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const BOOL created = ::CreateProcessW(
        config_.worker_exe.c_str(), mutable_command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &process);
    if (!created) {
        detail = "CreateProcess(AI worker) failed (" +
                 std::to_string(::GetLastError()) + ")";
        failed_ = true;
        LogFix("AI_WORKER_001", "failed", config_.session, 0, detail);
        Stop();
        return false;
    }
    process_ = process.hProcess;
    process_id_ = process.dwProcessId;
    if (job_) {
        if (!::AssignProcessToJobObject(job_, process_)) {
            LogFix("AI_WORKER_001", "job_assign_failed", config_.session, process_id_);
        }
    }
    ::ResumeThread(process.hThread);
    ::CloseHandle(process.hThread);
    const double started = NowMs();

    // The worker creates the named pipe server while it initializes. Wait for
    // the instance without blocking the process handle indefinitely.
    for (;;) {
        pipe_ = ::CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, 0, nullptr);
        if (pipe_ != INVALID_HANDLE_VALUE) {
            break;
        }
        if (::WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
            detail = "AI worker exited before IPC connect";
            failed_ = true;
            LogFix("AI_WORKER_001", "failed", config_.session, process_id_, detail);
            Stop();
            return false;
        }
        if (NowMs() - started > 15000.0) {
            detail = "AI worker IPC connect timeout";
            failed_ = true;
            LogFix("AI_IPC_002", "timeout", config_.session, process_id_, detail);
            Stop();
            return false;
        }
        ::Sleep(10);
    }
    DWORD mode = PIPE_READMODE_MESSAGE;
    ::SetNamedPipeHandleState(pipe_, &mode, nullptr, nullptr);

    aiipc::Message init = aiipc::Make(aiipc::MsgType::Init, config_.session);
    init.i0 = config_.input_w;
    init.i1 = config_.input_h;
    init.i2 = config_.sr_in_w;
    init.i3 = config_.sr_in_h;
    init.i4 = config_.sr_out_w;
    init.i5 = config_.sr_out_h;
    init.i6 = config_.preset;
    init.i7 = config_.quality;
    init.i8 = config_.frame_generation ? 1 : 0;
    init.i9 = config_.fg_multiplier;
    init.i10 = config_.neural_render ? 1 : 0;
    init.i11 = config_.nr_style;
    init.i12 = config_.nr_passes;
    init.f0 = config_.nr_intensity;
    init.f1 = config_.nr_tone;
    init.f2 = config_.nr_structure;
    init.f3 = config_.nr_skin;
    init.f4 = config_.nr_work_scale;
    init.i13 = config_.use_fsr ? 1 : 0;
    init.i14 = config_.fsr_quality;
    init.i15 = config_.fsr_variant;
    init.f5 = config_.fsr_sharpness;
    if (!WriteMessage(init, detail)) {
        failed_ = true;
        LogFix("AI_IPC_002", "failed", config_.session, process_id_, detail);
        Stop();
        return false;
    }

    aiipc::Message ready;
    std::string ready_detail;
    if (!ReadMessage(ready, 20000, ready_detail) ||
        (ready.type != static_cast<std::uint16_t>(aiipc::MsgType::Ready) &&
         ready.type != static_cast<std::uint16_t>(aiipc::MsgType::Error))) {
        detail = ready_detail.empty() ? "AI worker init timeout" : ready_detail;
        failed_ = true;
        LogFix("AI_WORKER_002", "failed", config_.session, process_id_, detail);
        Stop();
        return false;
    }
    if (ready.type == static_cast<std::uint16_t>(aiipc::MsgType::Error) ||
        ready.i6 == 0) {
        detail = ready.text[0] != '\0' ? ready.text : "AI worker reported init failure";
        failed_ = true;
        LogFix("AI_WORKER_002", "failed", config_.session, process_id_, detail);
        Stop();
        return false;
    }
    auto field = [&ready](int index) { return aiipc::ReadyField(ready, index); };
    const std::uint16_t worker_revision = aiipc::ProtocolRevision(ready);
    const std::uint16_t worker_capabilities = aiipc::Capabilities(ready);
    const aiipc::ProtocolNegotiation negotiation =
        aiipc::NegotiateProtocol(worker_revision, worker_capabilities);
    status_.protocol_revision = negotiation.revision;
    status_.capabilities = negotiation.capabilities;
    correlation_enabled_ =
        negotiation.revision == aiipc::kProtocolRevision &&
        (negotiation.capabilities & aiipc::kCapabilityFrameCorrelation) != 0;
    status_enabled_ =
        negotiation.revision == aiipc::kProtocolRevision &&
        (negotiation.capabilities & aiipc::kCapabilityWorkerStatus) != 0;
    if (worker_revision != negotiation.revision) {
        LogFix("AI_IPC_003", "protocol_fallback", config_.session,
               process_id_,
               "worker_revision=" + std::to_string(worker_revision) +
                   " negotiated=" + std::to_string(negotiation.revision) +
                   " engine_revision=" +
                   std::to_string(aiipc::kProtocolRevision));
    }
    status_.worker_ready = field(aiipc::ready::kWorkerReady) != 0;
    status_.sr_active = field(aiipc::ready::kSrActive) != 0;
    status_.dlaa_active = field(aiipc::ready::kDlaaActive) != 0;
    status_.dlssg_active = field(aiipc::ready::kDlssgActive) != 0;
    status_.mfg_active = field(aiipc::ready::kMfgActive) != 0;
    status_.proxy_present = field(aiipc::ready::kProxyPresent) != 0;
    status_.proxy_mapped = field(aiipc::ready::kProxyMapped) != 0;
    status_.proxy_ready = field(aiipc::ready::kProxyReady) != 0;
    status_.proxy_error = field(aiipc::ready::kProxyError) != 0;
    status_.nr_runtime_present = field(aiipc::ready::kNrRuntimePresent) != 0;
    status_.nr_runtime_valid = field(aiipc::ready::kNrRuntimeValid) != 0;
    status_.nr_initialized = field(aiipc::ready::kNrInitialized) != 0;
    status_.nr_active = field(aiipc::ready::kNrActive) != 0;
    status_.nr_processing = field(aiipc::ready::kNrProcessing) != 0;
    status_.nr_error = field(aiipc::ready::kNrError) != 0;
    status_.fsr_active = field(aiipc::ready::kFsr) != 0;
    status_.gpu_input = field(aiipc::ready::kGpuInput) != 0;
    status_.fallback = field(aiipc::ready::kFallback) != 0;
    status_.requested_multiplier = field(aiipc::ready::kRequested);
    status_.effective_multiplier = field(aiipc::ready::kEffective);
    status_.max_multiplier = field(aiipc::ready::kMax);
    status_.active_multiplier = status_.effective_multiplier;
    status_.generated = field(aiipc::ready::kGenerated);
    status_.nr_child_pid = field(aiipc::ready::kNrChildPid);
    status_.pipeline_mode = field(aiipc::ready::kPipelineMode);
    status_.fallback_flags =
        field(aiipc::ready::kFallback) != 0 ? aiipc::kFallbackActive : 0;
    // Ready is a worker-authored snapshot, so its values are confirmed. The
    // live Status/Pair messages replace them after this point.
    status_.effective_confirmed = status_.worker_ready;
    status_.status_confirmed = status_.worker_ready;
    status_.detail = ready.text;
    std::memcpy(duplicated_handles_, ready.handles, sizeof(duplicated_handles_));
    for (int i = 0; i < aiipc::kMaxHandles; ++i) {
        handles_[i] = reinterpret_cast<HANDLE>(duplicated_handles_[i]);
    }
    active_ = true;
    startup_ms_ = NowMs() - started;
    started_ms_ = NowMs();
    char status[192];
    std::snprintf(status, sizeof(status),
                  "duration_ms=%.1f output=%dx%d fg=%d gen=%d nr=%d fsr=%d gpu_in=%d",
                  startup_ms_, config_.sr_out_w, config_.sr_out_h, ready.i3, ready.i2,
                  ready.i5, ready.i13, status_.gpu_input ? 1 : 0);
    LogFix("AI_WORKER_002", "ready", config_.session, process_id_, status);
    return true;
}

void AiWorkerClient::Kill() {
    if (process_) {
        LogFix("AI_WORKER_003", "force_kill", config_.session, process_id_);
        ::TerminateProcess(process_, 1);
        ::WaitForSingleObject(process_, 500);
    }
    Stop();
}

void AiWorkerClient::Stop() {
    const bool had_process = process_ != nullptr;
    if (process_) {
        if (pipe_ != INVALID_HANDLE_VALUE) {
            std::string ignored;
            aiipc::Message shutdown = aiipc::Make(aiipc::MsgType::Shutdown, config_.session);
            WriteMessage(shutdown, ignored);
        }
        bool exited = ::WaitForSingleObject(process_, 3000) == WAIT_OBJECT_0;
        if (!exited) {
            LogFix("AI_WORKER_003", "force_terminate", config_.session, process_id_);
            ::TerminateProcess(process_, 1);
            exited = ::WaitForSingleObject(process_, 2000) == WAIT_OBJECT_0;
        }
        if (!exited) {
            LogFix("AI_WORKER_003", "exit_unconfirmed", config_.session, process_id_);
        }
    }
    if (had_process) {
        char status[128];
        std::snprintf(status, sizeof(status), "duration_ms=%.1f submitted=%llu outputs=%llu",
                      started_ms_ > 0.0 ? NowMs() - started_ms_ : 0.0,
                      static_cast<unsigned long long>(submitted_),
                      static_cast<unsigned long long>(outputs_));
        LogFix("AI_WORKER_003", "stopped", config_.session, process_id_, status);
    }
    CloseHandles();
    if (pipe_ != INVALID_HANDLE_VALUE) {
        ::CloseHandle(pipe_);
        pipe_ = INVALID_HANDLE_VALUE;
    }
    if (shm_) {
        ::UnmapViewOfFile(shm_);
        shm_ = nullptr;
    }
    if (mapping_) {
        ::CloseHandle(mapping_);
        mapping_ = nullptr;
    }
    if (process_) {
        ::CloseHandle(process_);
        process_ = nullptr;
    }
    if (job_) {
        ::CloseHandle(job_);
        job_ = nullptr;
    }
    process_id_ = 0;
    active_ = false;
    status_ = {};
    next_slot_ = 0;
    shm_bytes_ = 0;
    for (int i = 0; i < aiipc::kInputSlots; ++i) {
        input_leases_[i].reset();
        input_lease_frame_[i] = 0;
    }
    std::memset(duplicated_handles_, 0, sizeof(duplicated_handles_));
}

void AiWorkerClient::CloseHandles() {
    for (HANDLE& handle : handles_) {
        if (handle) {
            ::CloseHandle(handle);
            handle = nullptr;
        }
    }
}

bool AiWorkerClient::Submit(const DecodedFrame& frame, bool reset, std::string& detail) {
    if (!active_ || !shm_ || pipe_ == INVALID_HANDLE_VALUE) {
        detail = "AI worker is not active";
        return false;
    }
    if (frame.width != config_.input_w || frame.height != config_.input_h) {
        detail = "AI worker input geometry mismatch";
        return false;
    }
    const bool gpu_input = config_.gpu_input && status_.gpu_input &&
                           frame.gpu_shared && frame.gpu_fence &&
                           frame.gpu_fence_value != 0 && frame.gpu_lease;
    if (!gpu_input &&
        frame.rgba.size() != static_cast<std::size_t>(frame.width) * frame.height * 4u) {
        detail = "AI worker input has neither CPU pixels nor a GPU lease";
        return false;
    }
    const std::uint64_t begin = static_cast<std::uint64_t>(NowMs() * 1000.0);
    int slot = next_slot_;
    if (input_leases_[slot]) {
        // A GPU lease belongs to an in-flight frame. A CPU frame can still use
        // the other shared-memory slot; only fail when both are genuinely
        // leased.
        const int other = slot ^ 1;
        if (input_leases_[other]) {
            detail = "AI worker input slots are still leased";
            return false;
        }
        slot = other;
    }
    next_slot_ = slot ^ 1;
    const std::uint64_t pair_id = aiipc::NextPairId();
    const std::uint64_t qpc_submit = brp::diag::QpcNow();
    aiipc::Message message = aiipc::Make(aiipc::MsgType::Frame, config_.session, frame.id);
    aiipc::SetProtocol(message, status_.protocol_revision,
                       status_.capabilities);
    message.i0 = slot;
    message.i1 = frame.width;
    message.i2 = frame.height;
    message.i3 = reset ? 1 : 0;
    message.i4 = frame.pq ? 1 : 0;
    // Adaptive multiplier for the worker's existing DLSS-G feature. Zero is
    // reserved for "keep the current value".
    message.i6 = config_.fg_multiplier;
    if (correlation_enabled_) {
        aiipc::SetFrameCorrelation(message, pair_id, frame.session_id,
                                   qpc_submit);
    }
    HANDLE duplicated_texture = nullptr;
    HANDLE duplicated_fence = nullptr;
    if (gpu_input) {
        const BOOL texture_ok = ::DuplicateHandle(
            ::GetCurrentProcess(), static_cast<HANDLE>(frame.gpu_shared), process_,
            &duplicated_texture, 0, FALSE, DUPLICATE_SAME_ACCESS);
        const DWORD texture_error = texture_ok ? ERROR_SUCCESS : ::GetLastError();
        const BOOL fence_ok = texture_ok
                                  ? ::DuplicateHandle(
                                        ::GetCurrentProcess(),
                                        static_cast<HANDLE>(frame.gpu_fence), process_,
                                        &duplicated_fence, 0, FALSE,
                                        DUPLICATE_SAME_ACCESS)
                                  : FALSE;
        const DWORD fence_error = fence_ok ? ERROR_SUCCESS : ::GetLastError();
        if (!texture_ok || !fence_ok) {
            // DuplicateHandle creates the handle in the worker's handle table,
            // not in ours. There is no local copy to close here; the worker
            // closes its own handles after processing the frame.
            DWORD texture_flags = 0;
            DWORD fence_flags = 0;
            const bool texture_valid =
                ::GetHandleInformation(static_cast<HANDLE>(frame.gpu_shared),
                                       &texture_flags) != FALSE;
            const bool fence_valid =
                ::GetHandleInformation(static_cast<HANDLE>(frame.gpu_fence),
                                       &fence_flags) != FALSE;
            const DWORD worker_state = process_ ? ::WaitForSingleObject(process_, 0)
                                                : WAIT_FAILED;
            detail = "cannot duplicate AI GPU input handles (texture=" +
                     std::to_string(texture_error) + " fence=" +
                     std::to_string(fence_error) + " texture_valid=" +
                     (texture_valid ? "1" : "0") + " fence_valid=" +
                     (fence_valid ? "1" : "0") + " worker_state=" +
                     std::to_string(worker_state) + " lease_owner=" +
                     std::to_string(frame.gpu_lease ? frame.gpu_lease->owner_refs() : 0) +
                     ")";
            return false;
        }
        message.i5 = 1;
        message.gpu_fence_value = frame.gpu_fence_value;
        message.handles[0] = reinterpret_cast<std::uint64_t>(duplicated_texture);
        message.handles[1] = reinterpret_cast<std::uint64_t>(duplicated_fence);
        input_leases_[slot] = frame.gpu_lease;
        input_lease_frame_[slot] = frame.id;
    } else {
        auto* destination = reinterpret_cast<std::uint8_t*>(shm_) +
                            sizeof(aiipc::ShmHeader) +
                            static_cast<std::size_t>(slot) * shm_->slot_bytes;
        std::memcpy(destination, frame.rgba.data(), frame.rgba.size());
        shm_->frame_id[slot] = frame.id;
        message.i5 = 0;
    }
    const bool written = WriteMessage(message, detail);
    // The worker owns the duplicated handles as soon as the message is in the
    // pipe. Do NOT CloseHandle() them here: DuplicateHandle created them in
    // the worker's handle table, not in this process. Closing the numeric value
    // here can destroy an unrelated local handle that happens to share it.
    if (!written) {
        input_leases_[slot].reset();
        input_lease_frame_[slot] = 0;
        failed_ = true;
        active_ = false;
        LogFix("AI_IPC_002", "submit_failed", config_.session, process_id_, detail);
        return false;
    }
    if (gpu_input) {
        ++gpu_submitted_;
    }
    ++submitted_;
    last_submit_ms_ = static_cast<double>(static_cast<std::uint64_t>(NowMs() * 1000.0) - begin) /
                      1000.0;
    return true;
}

bool AiWorkerClient::Poll(Output& output) {
    if (!active_) {
        return false;
    }
    aiipc::Message message;
    while (PeekMessage(message)) {
        switch (static_cast<aiipc::MsgType>(message.type)) {
            case aiipc::MsgType::InputDone:
                break;
            case aiipc::MsgType::Error:
                if (message.i0 == 2) {
                    // GPU-input failure: frame-scoped. Keep the worker and its
                    // NGX/FG state alive; the engine retries or downgrades.
                    gpu_error_pending_ = true;
                    gpu_error_frame_ = message.frame_id;
                    return false;
                }
                error_ = message.text[0] != '\0' ? message.text : "AI worker error";
                failed_ = true;
                active_ = false;
                LogFix("AI_WORKER_004", "failed", config_.session, process_id_, error_);
                return false;
            case aiipc::MsgType::Bye:
                active_ = false;
                return false;
            case aiipc::MsgType::Status: {
                if (!status_enabled_ || !aiipc::StatusAvailable(message)) {
                    break;
                }
                if (!aiipc::ValidStatus(message)) {
                    error_ = "AI worker returned an invalid status message";
                    failed_ = true;
                    active_ = false;
                    LogFix("AI_WORKER_004", "invalid_status", config_.session,
                           process_id_, error_);
                    return false;
                }
                const std::uint64_t seq =
                    message.handles[aiipc::status::kStatusSeqHandle];
                if (seq != aiipc::kUnavailableU64 && last_status_seq_ != 0 &&
                    seq <= last_status_seq_) {
                    break;
                }
                last_status_seq_ = seq;
                status_.requested_multiplier = message.i0;
                status_.effective_multiplier = message.i1;
                status_.max_multiplier = message.i2;
                status_.active_multiplier = message.i3;
                status_.fallback_flags = message.i4;
                status_.worker_ready = message.i5 != 0;
                status_.pipeline_mode = message.i6;
                status_.status_reason = message.i7;
                status_.status_seq = seq;
                status_.qpc_status =
                    message.handles[aiipc::status::kStatusQpcHandle];
                status_.effective_confirmed =
                    (message.i8 & aiipc::kStatusEffectiveValid) != 0;
                status_.gpu_input =
                    (message.i8 & aiipc::kStatusGpuInput) != 0;
                status_.fallback =
                    (message.i4 & aiipc::kFallbackActive) != 0;
                status_.proxy_error =
                    (message.i4 & aiipc::kFallbackProxy) != 0;
                status_.nr_error =
                    (message.i4 & aiipc::kFallbackNr) != 0;
                status_.status_confirmed = true;
                status_.protocol_revision = aiipc::ProtocolRevision(message);
                status_.capabilities = aiipc::Capabilities(message);
                break;
            }
            case aiipc::MsgType::Pair: {
                if (!aiipc::ValidPair(message)) {
                    error_ = "AI worker returned an invalid Pair message";
                    failed_ = true;
                    active_ = false;
                    LogFix("AI_WORKER_004", "invalid_pair", config_.session,
                           process_id_, error_);
                    return false;
                }
                output = Output{};
                output.frame_id = message.frame_id;
                output.set = message.i0;
                output.generated = std::clamp(message.i1, 0, aiipc::kMaxGenerated);
                output.kind = message.i2;
                output.nr_active = message.i3 != 0;
                output.nr_processing = message.i4 != 0;
                output.nr_ms = message.f0;
                output.sr_ms = message.f1;
                output.fg_ms = message.f2;
                output.received_ms = NowMs();
                output.qpc_engine_receive = brp::diag::QpcNow();
                if (aiipc::CorrelationAvailable(message)) {
                    output.pair_id =
                        message.handles[aiipc::corr::kPairIdHandle];
                    output.output_seq =
                        message.handles[aiipc::corr::kPairOutputSeqHandle];
                    output.source_session =
                        message.handles[aiipc::corr::kPairSourceSessionHandle];
                    output.qpc_submit =
                        message.handles[aiipc::corr::kPairSubmitQpcHandle];
                    output.qpc_worker_receive =
                        message.handles[aiipc::corr::kPairReceiveQpcHandle];
                    output.qpc_worker_result =
                        message.handles[aiipc::corr::kPairResultQpcHandle];
                    output.generated_index = message.i5;
                    output.protocol_revision = aiipc::ProtocolRevision(message);
                    output.capabilities = aiipc::Capabilities(message);
                    const std::int32_t flags = message.i6;
                    output.correlation_valid =
                        (flags & aiipc::kPairCorrelationValid) != 0 &&
                        output.pair_id != aiipc::kUnavailableU64 &&
                        output.output_seq != aiipc::kUnavailableU64 &&
                        output.source_session != aiipc::kUnavailableU64 &&
                        output.qpc_submit != aiipc::kUnavailableU64 &&
                        output.qpc_worker_receive != aiipc::kUnavailableU64 &&
                        output.qpc_worker_result != aiipc::kUnavailableU64 &&
                        output.qpc_submit <= output.qpc_worker_receive &&
                        output.qpc_worker_receive <= output.qpc_worker_result &&
                        output.qpc_worker_result <= output.qpc_engine_receive &&
                        output.generated_index >= 0;
                    if ((flags & aiipc::kPairStatusValid) != 0) {
                        output.status_valid = true;
                        output.requested_multiplier = message.i7;
                        output.effective_multiplier = message.i8;
                        output.max_multiplier = message.i9;
                        output.active_multiplier = message.i10;
                        output.fallback_flags = message.i11;
                        status_.requested_multiplier = output.requested_multiplier;
                        status_.max_multiplier = output.max_multiplier;
                        status_.active_multiplier = output.active_multiplier;
                        status_.fallback_flags = output.fallback_flags;
                        if ((flags & aiipc::kPairEffectiveValid) != 0) {
                            status_.effective_multiplier =
                                output.effective_multiplier;
                            status_.effective_confirmed = true;
                        }
                        status_.status_confirmed = true;
                        status_.pipeline_mode = message.i12;
                        status_.fallback =
                            (output.fallback_flags & aiipc::kFallbackActive) != 0;
                        status_.proxy_error =
                            (output.fallback_flags & aiipc::kFallbackProxy) != 0;
                        status_.nr_error =
                            (output.fallback_flags & aiipc::kFallbackNr) != 0;
                        status_.generated = output.generated;
                    }
                }
                if (output.kind == static_cast<std::int32_t>(aiipc::PairKind::FrameGeneration)) {
                    const int base = output.set * (1 + aiipc::kMaxGenerated);
                    output.handle_count = output.generated + 1;
                    for (int i = 0; i < output.handle_count; ++i) {
                        output.handles[i] = handles_[base + i];
                    }
                } else {
                    output.handle_count = 1;
                    output.handles[0] = handles_[aiipc::kFgHandles + output.set];
                }
                for (int i = 0; i < output.handle_count; ++i) {
                    if (!output.handles[i]) {
                        error_ = "AI worker returned a closed shared handle";
                        failed_ = true;
                        active_ = false;
                        LogFix("AI_WORKER_004", "handle_missing", config_.session,
                               process_id_, error_);
                        return false;
                    }
                }
                ReleaseInputLease(output.frame_id);
                ++outputs_;
                return true;
            }
            default:
                break;
        }
    }
    return false;
}

bool AiWorkerClient::ConsumeGpuError(std::uint64_t& frame_id) {
    if (!gpu_error_pending_) {
        return false;
    }
    gpu_error_pending_ = false;
    frame_id = gpu_error_frame_;
    // The worker did not produce an output for this frame, so the input slot
    // would otherwise stay leased forever and poison every later submission.
    ReleaseInputLease(gpu_error_frame_);
    gpu_error_frame_ = 0;
    return true;
}

void AiWorkerClient::ReleaseInputLease(std::uint64_t frame_id) {
    if (frame_id == 0) {
        return;
    }
    for (int i = 0; i < aiipc::kInputSlots; ++i) {
        if (input_lease_frame_[i] == frame_id) {
            input_leases_[i].reset();
            input_lease_frame_[i] = 0;
        }
    }
}

void AiWorkerClient::Consume(std::int32_t set, std::int32_t kind) {
    if (!active_ || pipe_ == INVALID_HANDLE_VALUE) {
        return;
    }
    aiipc::Message message = aiipc::Make(aiipc::MsgType::Consumed, config_.session);
    aiipc::SetProtocol(message, status_.protocol_revision,
                       status_.capabilities);
    message.i0 = set;
    message.i1 = kind;
    std::string ignored;
    WriteMessage(message, ignored);
}

bool AiWorkerClient::alive() const {
    if (!active_ || !process_) {
        return false;
    }
    return ::WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
}

bool AiWorkerClient::WriteMessage(const aiipc::Message& message, std::string& detail) {
    DWORD written = 0;
    if (pipe_ == INVALID_HANDLE_VALUE ||
        !::WriteFile(pipe_, &message, sizeof(message), &written, nullptr) ||
        written != sizeof(message)) {
        detail = "AI pipe write failed (" + std::to_string(::GetLastError()) + ")";
        return false;
    }
    return true;
}

bool AiWorkerClient::PeekMessage(aiipc::Message& message) {
    if (pipe_ == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD available = 0;
    if (!::PeekNamedPipe(pipe_, nullptr, 0, nullptr, &available, nullptr)) {
        active_ = false;
        return false;
    }
    if (available < sizeof(message)) {
        return false;
    }
    DWORD read = 0;
    if (!::ReadFile(pipe_, &message, sizeof(message), &read, nullptr) ||
        read != sizeof(message) || !aiipc::Valid(message)) {
        error_ = "invalid AI IPC response";
        active_ = false;
        return false;
    }
    return true;
}

bool AiWorkerClient::ReadMessage(aiipc::Message& message, DWORD timeout_ms,
                                 std::string& detail) {
    const double start = NowMs();
    while (NowMs() - start < static_cast<double>(timeout_ms)) {
        if (PeekMessage(message)) {
            return true;
        }
        if (process_ && ::WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
            detail = "AI worker exited during IPC handshake";
            return false;
        }
        ::Sleep(5);
    }
    detail = "AI IPC handshake timeout";
    return false;
}

}  // namespace brp::media
