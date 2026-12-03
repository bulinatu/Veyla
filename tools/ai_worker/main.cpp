#include "diagnostics/frame_telemetry.h"
#include "media/ai_worker_ipc.h"
#include "media/ai_runtime.h"
#include "media/amd_fsr.h"
#include "media/fg_proxy.h"
#include "media/nv_dlss_fg.h"
#include "media/nv_dlss_sr.h"
#include "media/nv_dlssnr.h"
#include "media/rgba_scale.h"

#include <windows.h>
#include <mmsystem.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

using brp::media::aiipc::Message;
using brp::media::aiipc::MsgType;
using brp::media::aiipc::PairKind;

namespace {

HANDLE g_log = INVALID_HANDLE_VALUE;

std::string Narrow(const wchar_t* text) {
    if (!text) {
        return {};
    }
    const int bytes = ::WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr,
                                            nullptr);
    if (bytes <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(bytes - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), bytes, nullptr, nullptr);
    return out;
}

double NowMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void Log(const char* text);

void LogMemory(ID3D11Device* device, const char* tag) {
    if (!device) {
        return;
    }
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
    Microsoft::WRL::ComPtr<IDXGIAdapter> base;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) ||
        FAILED(dxgi->GetAdapter(&base)) || !base || FAILED(base.As(&adapter)) ||
        !adapter) {
        return;
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO local{};
    DXGI_QUERY_VIDEO_MEMORY_INFO non_local{};
    adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
    adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &non_local);
    char line[256];
    std::snprintf(line, sizeof(line),
                  "%s local_mb=%.1f non_local_mb=%.1f budget_mb=%.1f", tag,
                  static_cast<double>(local.CurrentUsage) / (1024.0 * 1024.0),
                  static_cast<double>(non_local.CurrentUsage) / (1024.0 * 1024.0),
                  static_cast<double>(local.Budget) / (1024.0 * 1024.0));
    Log(line);
}

void Log(const char* text) {
    if (g_log == INVALID_HANDLE_VALUE) {
        return;
    }
    SYSTEMTIME time{};
    ::GetLocalTime(&time);
    char line[1024];
    const int count = std::snprintf(line, sizeof(line),
                                    "%04d-%02d-%02d %02d:%02d:%02d.%03d [ai-worker] %s\n",
                                    time.wYear, time.wMonth, time.wDay, time.wHour,
                                    time.wMinute, time.wSecond, time.wMilliseconds,
                                    text != nullptr ? text : "");
    if (count > 0) {
        DWORD written = 0;
        ::WriteFile(g_log, line, static_cast<DWORD>(count), &written, nullptr);
    }
}

bool ReadMessage(HANDLE pipe, Message& message) {
    DWORD read = 0;
    if (!::ReadFile(pipe, &message, sizeof(message), &read, nullptr)) {
        return false;
    }
    return read == sizeof(message) && brp::media::aiipc::Valid(message);
}

bool WriteMessage(HANDLE pipe, const Message& message) {
    DWORD written = 0;
    return ::WriteFile(pipe, &message, sizeof(message), &written, nullptr) != FALSE &&
           written == sizeof(message);
}

bool CreateNvidiaDevice(ID3D11Device** device, ID3D11DeviceContext** context,
                        std::string& detail) {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        detail = "CreateDXGIFactory1 failed";
        return false;
    }
    for (UINT index = 0; index < 16; ++index) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(index, &adapter) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (desc.VendorId != 0x10DE) {
            continue;
        }
        UINT flags = 0;
#ifdef _DEBUG
        flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1,
                                            D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL got{};
        const HRESULT hr = ::D3D11CreateDevice(
            adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels,
            static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, device, &got,
            context);
        if (FAILED(hr)) {
            detail = "D3D11CreateDevice failed (0x" + std::to_string(hr) + ")";
            return false;
        }
        wchar_t line[256];
        _snwprintf_s(line, std::size(line), _TRUNCATE,
                     L"adapter=%ls vendor=0x%04X luid=%08lX:%08lX",
                     desc.Description, desc.VendorId,
                     static_cast<unsigned long>(desc.AdapterLuid.HighPart),
                     static_cast<unsigned long>(desc.AdapterLuid.LowPart));
        Log(Narrow(line).c_str());
        return true;
    }
    detail = "no NVIDIA adapter";
    return false;
}

std::wstring ArgValue(int argc, wchar_t** argv, const wchar_t* key) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::wcscmp(argv[i], key) == 0) {
            return argv[i + 1];
        }
    }
    return {};
}

int ArgInt(int argc, wchar_t** argv, const wchar_t* key, int fallback) {
    const std::wstring value = ArgValue(argc, argv, key);
    if (value.empty()) {
        return fallback;
    }
    wchar_t* end = nullptr;
    const long parsed = std::wcstol(value.c_str(), &end, 10);
    return end == value.c_str() ? fallback : static_cast<int>(parsed);
}

bool DuplicateIntoMain(HANDLE source, HANDLE main_process, std::uint64_t* out) {
    if (!source || source == INVALID_HANDLE_VALUE || !main_process) {
        return false;
    }
    HANDLE remote = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), source, main_process, &remote, 0,
                           FALSE, DUPLICATE_SAME_ACCESS)) {
        return false;
    }
    *out = reinterpret_cast<std::uint64_t>(remote);
    return true;
}

struct Session {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    std::unique_ptr<brp::media::NvDlssSr> sr;
    std::unique_ptr<brp::media::NvDlssFg> fg;
    std::unique_ptr<brp::media::AmdFsr> fsr;
    std::unique_ptr<brp::media::NvDlssnr> nr;
    bool use_fsr = false;
    int input_w = 0;
    int input_h = 0;
    int sr_in_w = 0;
    int sr_in_h = 0;
    int sr_out_w = 0;
    int sr_out_h = 0;
    int generated = 0;
    int requested_multiplier = 2;
    int effective_multiplier = 0;
    int max_multiplier = 0;
    int last_multiplier_command = -1;
    bool sr_active = false;
    bool dlaa_active = false;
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
    bool fallback = false;
    bool gpu_input_capable = false;
    bool correlation_enabled = false;
    bool status_enabled = false;
    std::uint16_t negotiated_revision = 0;
    std::uint16_t negotiated_capabilities = 0;
    int active_multiplier = 0;
    int fallback_flags = 0;
    int status_reason = 0;
    int pipeline_mode = 0;
    std::uint64_t output_seq = 0;
    std::uint64_t status_seq = 0;
    std::string startup_detail;
    std::uint32_t free_sets = 0;
    std::vector<std::uint8_t> input;
    std::vector<std::uint8_t> scaled;
    std::vector<std::uint8_t> nr_out;

    ~Session() {
        fsr.reset();
        fg.reset();
        sr.reset();
        nr.reset();
        if (context) {
            context->Release();
            context = nullptr;
        }
        if (device) {
            device->Release();
            device = nullptr;
        }
    }

    bool Start(const Message& init, const std::wstring& ngx_dir,
               const std::wstring& nr_dir, const std::wstring& dlssg_dir,
               const std::wstring& fsr_dir, bool force_2x, bool proxy_files,
               bool proxy_is_mapped, bool proxy_is_ready,
               const brp::media::runtime::AiRuntimeStatus& runtime,
               std::string& detail) {
        input_w = init.i0;
        input_h = init.i1;
        sr_in_w = init.i2;
        sr_in_h = init.i3;
        sr_out_w = init.i4;
        sr_out_h = init.i5;
        if (input_w <= 0 || input_h <= 0 || sr_in_w <= 0 || sr_in_h <= 0 ||
            sr_out_w <= 0 || sr_out_h <= 0) {
            detail = "invalid worker geometry";
            return false;
        }
        requested_multiplier = std::clamp(init.i9, 2, 6);
        last_multiplier_command = requested_multiplier;
        this->proxy_present = proxy_files;
        this->proxy_mapped = proxy_is_mapped;
        this->proxy_ready = proxy_is_ready;
        this->proxy_error = proxy_files && !proxy_is_ready;
        nr_runtime_present = runtime.nr.present;
        nr_runtime_valid = runtime.nr.valid;
        if (!runtime.nr.error.empty()) {
            startup_detail += "nr: " + runtime.nr.error + "; ";
        }
        if (!CreateNvidiaDevice(&device, &context, detail)) {
            return false;
        }
        // NR is an external worker process and does not touch the NGX/D3D
        // feature objects, so initialize it concurrently with SR/FG. This cuts
        // the serial startup path by roughly the NR worker launch time.
        std::future<bool> nr_future;
        if (init.i10 != 0 && !nr_runtime_valid) {
            nr_error = true;
            startup_detail += "nr: runtime validation failed; ";
            Log("NR requested but the runtime did not validate; bypassing");
        } else if (init.i10 != 0) {
            brp::media::NvDlssnr::Options options;
            options.style = std::clamp(init.i11, 0, 2);
            options.intensity = init.f0;
            options.local_tone = init.f1;
            options.local_structure = init.f2;
            options.skin_structure = init.f3;
            options.work_scale = init.f4 > 0.0f ? init.f4 : 1.0f;
            options.passes = std::max(1, init.i12);
            // The AI worker owns the only DLSS-G proxy. The NR child is a
            // separate nvngx.dll --live process and must never be a second
            // proxy host.
            options.inject_fg_proxy = false;
            nr = std::make_unique<brp::media::NvDlssnr>();
            const std::wstring dir = nr_dir;
            const int width = input_w;
            const int height = input_h;
            nr_future = std::async(std::launch::async, [this, dir, width, height, options]() {
                std::string nr_detail;
                if (!nr->Start((std::filesystem::path(dir) / L"nvngx.dll").wstring(), dir,
                               width, height, options, nr_detail)) {
                    Log(("NR unavailable: " + nr_detail).c_str());
                    startup_detail += "nr start: " + nr_detail + "; ";
                    return false;
                }
                return true;
            });
        }
        use_fsr = init.i13 != 0;
        if (use_fsr) {
            // FSR SR is isolated here. FSR-G remains on the in-process path
            // because it needs the existing motion estimator; the main process
            // never starts this worker for an FSR-G session.
            if (init.i8 != 0) {
                detail = "FSR-G is not supported in the AI worker";
                return false;
            }
            fsr = std::make_unique<brp::media::AmdFsr>();
            if (!fsr->LoadRuntime(fsr_dir, detail) ||
                !fsr->Initialize(device, context, sr_in_w, sr_in_h, sr_out_w, sr_out_h,
                                 static_cast<brp::media::AmdFsr::Variant>(
                                     std::clamp(init.i15, 0, 2)),
                                 false, detail)) {
                return false;
            }
            fsr->SetSharpness(init.f5);
            fsr->SetResetEachFrame(true);
            sr_active = true;
        } else {
            sr = std::make_unique<brp::media::NvDlssSr>();
            if (!sr->LoadRuntime(ngx_dir, detail)) {
                return false;
            }
            if (!sr->Initialize(device, context, sr_in_w, sr_in_h, sr_out_w, sr_out_h,
                                init.i6, init.i7, detail)) {
                return false;
            }
            sr_active = true;
            dlaa_active = init.i7 >= 5;
            if (init.i8 != 0) {
                fg = std::make_unique<brp::media::NvDlssFg>();
                const bool official_only = force_2x && requested_multiplier > 2;
                if (!fg->Start(device, dlssg_dir, sr_out_w, sr_out_h,
                               requested_multiplier, detail, sr->device12(),
                               official_only)) {
                    if (official_only) {
                        // A mapped-but-unarmed proxy can make NGX reject the
                        // feature. Retry once on the signed official runtime;
                        // this is the required 2x fallback, not a silent 4x.
                        Log(("DLSS-G proxy path failed; retrying official 2x: " +
                             detail)
                                .c_str());
                        fg->Stop();
                        detail.clear();
                        if (!fg->Start(device, dlssg_dir, sr_out_w, sr_out_h, 2, detail,
                                       sr->device12(), true)) {
                            return false;
                        }
                        proxy_error = true;
                    } else {
                        return false;
                    }
                }
                if (const char* capture_dir = std::getenv("VEYLA_FG_CAPTURE_DIR")) {
                    if (capture_dir && *capture_dir) {
                        int capture_frames = 12;
                        if (const char* capture_count =
                                std::getenv("VEYLA_FG_CAPTURE_FRAMES")) {
                            capture_frames = std::max(1, std::atoi(capture_count));
                        }
                        fg->StartCapture(capture_frames, capture_dir);
                    }
                }
                generated = fg->actual_generated();
                effective_multiplier = fg->effective_multiplier();
                max_multiplier = fg->max_multiplier();
                requested_multiplier = fg->requested_multiplier();
                fallback = effective_multiplier > 0 &&
                           requested_multiplier != effective_multiplier;
                // 0.4.x arms the backend when the DLSS-G feature/runtime is
                // requested, not merely when the proxy maps. Re-check now that
                // NvDlssFg has loaded the feature.
                if (proxy_mapped && !proxy_ready) {
                    proxy_ready = brp::media::DlssgProxyReady();
                    proxy_error = !proxy_ready;
                }
                free_sets = (1u << fg->output_set_count()) - 1u;
            }
        }
        if (nr_future.valid()) {
            if (!nr_future.get()) {
                nr.reset();
                nr_error = true;
            }
        }
        nr_initialized = nr != nullptr;
        nr_active = nr != nullptr;
        nr_processing = nr != nullptr;
        gpu_input_capable = sr && !use_fsr && !nr &&
                            sr_in_w == input_w && sr_in_h == input_h;
        pipeline_mode = (sr_active ? 1 : 0) | (fg ? 2 : 0) |
                        (nr_active ? 4 : 0);
        const brp::media::aiipc::ProtocolNegotiation negotiation =
            brp::media::aiipc::NegotiateProtocol(
                brp::media::aiipc::ProtocolRevision(init),
                brp::media::aiipc::Capabilities(init));
        negotiated_revision = negotiation.revision;
        negotiated_capabilities = negotiation.capabilities;
        correlation_enabled =
            negotiated_revision == brp::media::aiipc::kProtocolRevision &&
            (negotiated_capabilities &
             brp::media::aiipc::kCapabilityFrameCorrelation) != 0;
        status_enabled =
            negotiated_revision == brp::media::aiipc::kProtocolRevision &&
            (negotiated_capabilities &
             brp::media::aiipc::kCapabilityWorkerStatus) != 0;
        RefreshStatus();
        input.resize(static_cast<std::size_t>(input_w) * input_h * 4u);
        return true;
    }

    bool SetMultiplier(int multiplier, std::string& detail) {
        if (!fg) {
            return true;
        }
        if (!fg->SetMultiplier(multiplier, detail)) {
            status_reason = 1;
            return false;
        }
        requested_multiplier = fg->requested_multiplier();
        effective_multiplier = fg->effective_multiplier();
        generated = fg->actual_generated();
        max_multiplier = fg->max_multiplier();
        fallback = effective_multiplier > 0 &&
                   requested_multiplier != effective_multiplier;
        status_reason = 0;
        RefreshStatus();
        return true;
    }

    void RefreshStatus() {
        active_multiplier = effective_multiplier > 0 ? effective_multiplier
                                                     : (fg ? 1 : 0);
        fallback_flags = 0;
        if (fallback) {
            fallback_flags |= brp::media::aiipc::kFallbackActive;
        }
        if (proxy_error) {
            fallback_flags |= brp::media::aiipc::kFallbackProxy;
        }
        if (nr_error) {
            fallback_flags |= brp::media::aiipc::kFallbackNr;
        }
    }

    void SendStatus(HANDLE pipe, std::uint64_t session_id) {
        if (!status_enabled) {
            return;
        }
        Message status = brp::media::aiipc::Make(
            MsgType::Status, session_id);
        brp::media::aiipc::SetProtocol(status, negotiated_revision,
                                       negotiated_capabilities);
        std::int32_t flags = brp::media::aiipc::kStatusWorkerReady |
                             brp::media::aiipc::kStatusFallbackValid;
        if (effective_multiplier > 0) {
            flags |= brp::media::aiipc::kStatusEffectiveValid;
        }
        if (gpu_input_capable) {
            flags |= brp::media::aiipc::kStatusGpuInput;
        }
        brp::media::aiipc::SetStatus(
            status, requested_multiplier, effective_multiplier,
            max_multiplier, active_multiplier, fallback_flags, 1,
            pipeline_mode, status_reason, flags, ++status_seq,
            brp::diag::QpcNow());
        WriteMessage(pipe, status);
    }

    bool ProcessGpu(HANDLE texture, HANDLE fence, std::uint64_t fence_value, bool reset,
                    std::string& detail, int* set, int* generated_out, float* nr_ms,
                    float* sr_ms, float* fg_ms) {
        *nr_ms = 0.0f;
        *sr_ms = 0.0f;
        *fg_ms = 0.0f;
        if (!sr || fsr || nr || sr_in_w != input_w || sr_in_h != input_h) {
            detail = "GPU input requires DLSS SR without NR/FSR/downscale";
            return false;
        }
        DWORD texture_flags = 0;
        DWORD fence_flags = 0;
        const bool texture_valid =
            ::GetHandleInformation(texture, &texture_flags) != FALSE;
        const bool fence_valid = ::GetHandleInformation(fence, &fence_flags) != FALSE;
        if (!texture_valid || !fence_valid) {
            char text[192];
            std::snprintf(text, sizeof(text),
                          "GPU input handle invalid (texture=%p valid=%d "
                          "fence=%p valid=%d)",
                          reinterpret_cast<void*>(texture), texture_valid ? 1 : 0,
                          reinterpret_cast<void*>(fence), fence_valid ? 1 : 0);
            detail = text;
            return false;
        }
        const double sr_started = NowMs();
        brp::media::NvDlssSr::Frame sr_frame;
        if (!sr->ProcessShared(texture, fence, fence_value, sr_in_w, sr_in_h,
                               sr_frame, detail, false)) {
            return false;
        }
        *sr_ms = static_cast<float>(NowMs() - sr_started);
        if (!fg) {
            *set = sr->last_output_slot();
            *generated_out = 0;
            return true;
        }
        const int next_set = fg->next_output_set();
        if ((free_sets & (1u << next_set)) == 0) {
            detail = "FG output set still owned by presentation";
            return false;
        }
        const double fg_started = NowMs();
        if (!fg->ProcessShared(sr->SharedHandle(), sr_out_w, sr_out_h, reset, detail)) {
            return false;
        }
        *fg_ms = static_cast<float>(NowMs() - fg_started);
        *set = fg->last_output_set();
        *generated_out = static_cast<int>(fg->Frames().size()) - 1;
        free_sets &= ~(1u << *set);
        return true;
    }

    bool Process(const std::vector<std::uint8_t>& source, bool reset, bool hdr,
                 std::string& detail, int* set, int* generated_out, float* nr_ms,
                 float* sr_ms, float* fg_ms) {
        *nr_ms = 0.0f;
        *sr_ms = 0.0f;
        *fg_ms = 0.0f;
        const std::uint8_t* sr_input = source.data();
        if (hdr && nr) {
            // HDR10/PQ input has no agreed NR guide space in this worker.
            // Keep NR bypassed for the frame instead of feeding wrong data.
            nr_processing = false;
        } else if (nr && !nr->alive()) {
            Log("NR worker exited; bypassing Neural Rendering for this session");
            nr.reset();
            nr_error = true;
            nr_active = false;
            nr_processing = false;
        }
        if (nr && !hdr) {
            const double started = NowMs();
            std::string nr_detail;
            if (nr->Process(source.data(), input_w, input_h, nr_out, nr_detail) &&
                nr_out.size() == source.size()) {
                sr_input = nr_out.data();
                nr_processing = true;
            } else {
                Log(("NR fallback: " + nr_detail).c_str());
                nr_error = true;
                nr_processing = false;
            }
            *nr_ms = static_cast<float>(NowMs() - started);
        }
        if (sr_in_w != input_w || sr_in_h != input_h) {
            scaled.resize(static_cast<std::size_t>(sr_in_w) * sr_in_h * 4u);
            std::vector<std::uint16_t> temp;
            brp::media::DownscaleRgba(sr_input, input_w, input_h, scaled.data(),
                                      sr_in_w, sr_in_h, temp);
            sr_input = scaled.data();
        }
        if (fsr) {
            const double fsr_started = NowMs();
            if (!fsr->Process(sr_input, sr_in_w, sr_in_h, 1000.0f / 60.0f, detail)) {
                return false;
            }
            *sr_ms = static_cast<float>(NowMs() - fsr_started);
            *set = 0;
            *generated_out = 0;
            return true;
        }
        const double sr_started = NowMs();
        brp::media::NvDlssSr::Frame sr_frame;
        // Async SR: the previous completed output is consumed, matching the
        // in-process path and overlapping the GPU evaluation with the next
        // stage. The first frame still waits because there is no output yet.
        if (!sr->Process(sr_input, sr_in_w, sr_in_h, sr_frame, detail, false)) {
            return false;
        }
        *sr_ms = static_cast<float>(NowMs() - sr_started);
        if (!fg) {
            *set = sr->last_output_slot();
            *generated_out = 0;
            return true;
        }
        const int next_set = fg->next_output_set();
        if ((free_sets & (1u << next_set)) == 0) {
            detail = "FG output set still owned by presentation";
            return false;
        }
        const double fg_started = NowMs();
        if (!fg->ProcessShared(sr->SharedHandle(), sr_out_w, sr_out_h, reset, detail)) {
            return false;
        }
        *fg_ms = static_cast<float>(NowMs() - fg_started);
        *set = fg->last_output_set();
        *generated_out = static_cast<int>(fg->Frames().size()) - 1;
        free_sets &= ~(1u << *set);
        return true;
    }
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    const std::wstring pipe_name = ArgValue(argc, argv, L"--pipe");
    const std::wstring shm_name = ArgValue(argc, argv, L"--shm");
    const std::wstring log_path = ArgValue(argc, argv, L"--log");
    const std::wstring ngx_dir = ArgValue(argc, argv, L"--ngx-dir");
    const std::wstring nr_dir = ArgValue(argc, argv, L"--nr-dir");
    std::wstring dlssg_dir = ArgValue(argc, argv, L"--dlssg-dir");
    if (dlssg_dir.empty()) {
        // Older engines only passed --nr-dir. Keep that layout working for a
        // mixed development folder; the RC package always passes both.
        dlssg_dir = nr_dir;
    }
    std::wstring fg_proxy_dir = ArgValue(argc, argv, L"--fg-proxy-dir");
    const bool sm86_proxy = ArgInt(argc, argv, L"--sm86-proxy", 0) != 0;
    const int fg_multiplier_arg = ArgInt(argc, argv, L"--fg-multiplier", 2);
    if (fg_proxy_dir.empty()) {
        fg_proxy_dir = nr_dir;
    }
    const std::wstring fsr_dir = ArgValue(argc, argv, L"--fsr-dir");
    const std::wstring pid_text = ArgValue(argc, argv, L"--main-pid");
    const std::uint64_t session_id =
        std::wcstoull(ArgValue(argc, argv, L"--session").c_str(), nullptr, 10);
    if (pipe_name.empty() || shm_name.empty()) {
        return 2;
    }
    if (!log_path.empty()) {
        g_log = ::CreateFileW(log_path.c_str(), FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    HANDLE main_process = nullptr;
    if (!pid_text.empty()) {
        main_process = ::OpenProcess(PROCESS_DUP_HANDLE, FALSE,
                                     std::wcstoul(pid_text.c_str(), nullptr, 10));
    }
    HANDLE pipe = ::CreateNamedPipeW(
        pipe_name.c_str(), PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 1, 1 << 20, 1 << 20, 0,
        nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        Log("CreateNamedPipe failed");
        return 2;
    }
    if (!::ConnectNamedPipe(pipe, nullptr) && ::GetLastError() != ERROR_PIPE_CONNECTED) {
        Log("worker pipe connect failed");
        ::CloseHandle(pipe);
        return 2;
    }
    HANDLE mapping = ::OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shm_name.c_str());
    if (!mapping) {
        Log("worker shared memory open failed");
        ::CloseHandle(pipe);
        return 2;
    }
    auto* shm = static_cast<brp::media::aiipc::ShmHeader*>(
        ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
    if (!shm || shm->magic != brp::media::aiipc::kShmMagic) {
        Log("worker shared memory map failed");
        ::CloseHandle(mapping);
        ::CloseHandle(pipe);
        return 2;
    }

    Message message;
    if (!ReadMessage(pipe, message) ||
        message.type != static_cast<std::uint16_t>(MsgType::Init)) {
        Log("worker init message missing");
        return 2;
    }
    wchar_t exe_path[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    const std::wstring install_dir =
        std::filesystem::path(exe_path).parent_path().wstring();
    const brp::media::runtime::AiRuntimeStatus runtime =
        brp::media::runtime::InspectAiRuntime(install_dir, nr_dir);
    std::error_code proxy_ec;
    const bool proxy_present =
        runtime.proxy.present ||
        ((std::filesystem::exists(std::filesystem::path(fg_proxy_dir) / L"fg" /
                                      L"version.dll",
                                  proxy_ec) ||
          std::filesystem::exists(std::filesystem::path(fg_proxy_dir) / L"fg" /
                                      L"winmm.dll",
                                  proxy_ec)) &&
         std::filesystem::exists(std::filesystem::path(fg_proxy_dir) / L"fg" /
                                     L"dlssg_sm86" / L"runtime" /
                                     L"nvngx_dlssg.dll",
                                 proxy_ec));
    const bool wants_mfg = sm86_proxy && message.i8 != 0 && message.i9 > 2;
    bool proxy_mapped = false;
    bool proxy_ready = false;
    std::string proxy_detail;
    if (wants_mfg) {
        // This must happen before NvDlssSr::LoadRuntime/NGX initialization.
        // The proxy package is loaded from fg\winmm.dll when it is the first
        // winmm in the process, otherwise from the renamed copy. The first
        // timer call below is deliberately after the map so the proxy sees a
        // clean winmm state.
        proxy_mapped = brp::media::LoadDlssgProxy(fg_proxy_dir, proxy_detail);
    }
    // The proxy's forwarded winmm path is armed before the first timer call.
    // Steady-state processing still gets the 1 ms timer resolution.
    ::timeBeginPeriod(1);
    if (wants_mfg && proxy_mapped) {
        proxy_ready =
            brp::media::EnsureDlssgProxyReady(fg_proxy_dir, 3000, proxy_detail);
        Log(("fgproxy: mapped=1 ready=" + std::to_string(proxy_ready ? 1 : 0) +
             " detail=" + proxy_detail)
                .c_str());
    } else if (wants_mfg) {
        Log(("fgproxy: mapped=0 ready=0 detail=" + proxy_detail).c_str());
    }
    if (fg_multiplier_arg > 2 && message.i9 != fg_multiplier_arg) {
        Log("fg-multiplier argument differs from Init; Init is authoritative");
    }

    Session session;
    std::string detail;
    if (!session.Start(message, ngx_dir, nr_dir, dlssg_dir, fsr_dir,
                       wants_mfg && !proxy_mapped, proxy_present, proxy_mapped,
                       proxy_ready, runtime, detail)) {
        Message error = brp::media::aiipc::Make(MsgType::Error, message.session);
        error.i0 = 1;
        std::snprintf(error.text, sizeof(error.text), "%s", detail.c_str());
        WriteMessage(pipe, error);
        Log(("init failed: " + detail).c_str());
        return 3;
    }
    if (session.proxy_ready) {
        proxy_detail.clear();
    }

    Message ready = brp::media::aiipc::Make(MsgType::Ready, message.session);
    brp::media::aiipc::SetProtocol(ready, session.negotiated_revision,
                                   session.negotiated_capabilities);
    using namespace brp::media::aiipc;
    SetReadyField(ready, ready::kSrWidth, session.sr_out_w);
    SetReadyField(ready, ready::kSrHeight, session.sr_out_h);
    SetReadyField(ready, ready::kGenerated, session.generated);
    SetReadyField(ready, ready::kFgActive, session.fg ? 1 : 0);
    SetReadyField(ready, ready::kWorkerReady, 1);
    SetReadyField(ready, ready::kNrInitialized, session.nr_initialized ? 1 : 0);
    SetReadyField(ready, ready::kOk, 1);
    SetReadyField(ready, ready::kOutputSets,
                  session.fg ? session.fg->output_set_count()
                             : (session.fsr ? 1 : session.sr->output_slot_count()));
    SetReadyField(ready, ready::kProxyPresent, session.proxy_present ? 1 : 0);
    SetReadyField(ready, ready::kProxyMapped, session.proxy_mapped ? 1 : 0);
    SetReadyField(ready, ready::kProxyReady, session.proxy_ready ? 1 : 0);
    SetReadyField(ready, ready::kRequested, session.requested_multiplier);
    SetReadyField(ready, ready::kEffective, session.effective_multiplier);
    SetReadyField(ready, ready::kFsr, session.use_fsr ? 1 : 0);
    SetReadyField(ready, ready::kMax, session.max_multiplier);
    SetReadyField(ready, ready::kNrActive, session.nr_active ? 1 : 0);
    SetReadyField(ready, ready::kNrChildPid,
                  session.nr ? static_cast<std::int32_t>(session.nr->worker_pid())
                             : 0);
    SetReadyField(ready, ready::kNrProcessing, session.nr_processing ? 1 : 0);
    SetReadyField(ready, ready::kSrActive, session.sr_active ? 1 : 0);
    SetReadyField(ready, ready::kDlaaActive, session.dlaa_active ? 1 : 0);
    SetReadyField(ready, ready::kDlssgActive, session.fg ? 1 : 0);
    const bool mfg_active = session.fg && session.effective_multiplier > 2 &&
                            (session.proxy_ready || !wants_mfg);
    SetReadyField(ready, ready::kMfgActive, mfg_active ? 1 : 0);
    SetReadyField(ready, ready::kPipelineMode, session.pipeline_mode);
    SetReadyField(ready, ready::kNrRuntimePresent,
                  session.nr_runtime_present ? 1 : 0);
    SetReadyField(ready, ready::kNrRuntimeValid, session.nr_runtime_valid ? 1 : 0);
    SetReadyField(ready, ready::kProxyError, session.proxy_error ? 1 : 0);
    SetReadyField(ready, ready::kNrError, session.nr_error ? 1 : 0);
    SetReadyField(ready, ready::kFallback, session.fallback ? 1 : 0);
    SetReadyField(ready, ready::kGpuInput,
                  session.gpu_input_capable ? 1 : 0);
    if (!session.startup_detail.empty() || !proxy_detail.empty()) {
        std::snprintf(ready.text, sizeof(ready.text), "%s%s",
                      session.startup_detail.c_str(), proxy_detail.c_str());
    }
    if (session.fg) {
        for (int set = 0; set < session.fg->output_set_count(); ++set) {
            const int count = std::min(session.fg->output_count(set), 1 + brp::media::aiipc::kMaxGenerated);
            for (int i = 0; i < count; ++i) {
                const int index = set * (1 + brp::media::aiipc::kMaxGenerated) + i;
                if (!DuplicateIntoMain(session.fg->output_handle(set, i), main_process,
                                       &ready.handles[index])) {
                    std::snprintf(ready.text, sizeof(ready.text),
                                  "duplicate FG handle failed set=%d index=%d", set, i);
                    ready.i6 = 0;
                }
            }
        }
    } else if (session.fsr) {
        if (!DuplicateIntoMain(session.fsr->SharedHandle(), main_process,
                               &ready.handles[brp::media::aiipc::kFgHandles])) {
            std::snprintf(ready.text, sizeof(ready.text),
                          "duplicate FSR handle failed");
            ready.i6 = 0;
        }
    } else {
        for (int slot = 0; slot < session.sr->output_slot_count(); ++slot) {
            if (!DuplicateIntoMain(session.sr->output_handle(slot), main_process,
                                   &ready.handles[brp::media::aiipc::kFgHandles + slot])) {
                std::snprintf(ready.text, sizeof(ready.text),
                              "duplicate SR handle failed slot=%d", slot);
                ready.i6 = 0;
            }
        }
    }
    if (!WriteMessage(pipe, ready)) {
        return 2;
    }
    // Live worker-authoritative status follows Ready when the engine negotiated
    // revision 4. It is sent only on startup/change, never per frame.
    session.SendStatus(pipe, session_id);
    {
        char line[320];
        std::snprintf(line, sizeof(line),
                      "ready fsr=%d nr=%d sr_async=1 requested=%d effective=%d "
                      "max=%d generated=%d proxy_present=%d proxy_mapped=%d "
                      "proxy_ready=%d fallback=%d",
                      session.use_fsr ? 1 : 0, session.nr ? 1 : 0,
                      session.requested_multiplier, session.effective_multiplier,
                      session.max_multiplier, session.generated,
                      session.proxy_present ? 1 : 0, session.proxy_mapped ? 1 : 0,
                      session.proxy_ready ? 1 : 0, session.fallback ? 1 : 0);
        Log(line);
    }
    LogMemory(session.device, "ready");

    bool running = true;
    while (running) {
        Message command;
        if (!ReadMessage(pipe, command)) {
            break;
        }
        if (command.session != session_id) {
            Log("session mismatch; ignoring");
            continue;
        }
        switch (static_cast<MsgType>(command.type)) {
            case MsgType::Shutdown:
                running = false;
                break;
            case MsgType::Consumed:
                if (session.fg &&
                    command.i1 == static_cast<int>(PairKind::FrameGeneration)) {
                    session.free_sets = brp::media::aiipc::MarkOutputSetFree(
                        session.free_sets, command.i0,
                        session.fg->output_set_count());
                }
                break;
            case MsgType::Frame: {
                const std::uint64_t qpc_receive = brp::diag::QpcNow();
                const bool gpu_input = command.i5 != 0;
                const std::uint64_t pair_id =
                    command.handles[brp::media::aiipc::corr::kFramePairIdHandle];
                const std::uint64_t source_session =
                    command.handles[brp::media::aiipc::corr::kFrameSourceSessionHandle];
                const std::uint64_t qpc_submit =
                    command.handles[brp::media::aiipc::corr::kFrameSubmitQpcHandle];
                const bool correlation =
                    session.correlation_enabled &&
                    brp::media::aiipc::CorrelationAvailable(command) &&
                    pair_id != brp::media::aiipc::kUnavailableU64 &&
                    pair_id != 0 &&
                    source_session != brp::media::aiipc::kUnavailableU64 &&
                    qpc_submit != brp::media::aiipc::kUnavailableU64;
                if (command.i6 >= 2 &&
                    command.i6 != session.last_multiplier_command) {
                    session.last_multiplier_command = command.i6;
                    std::string mult_detail;
                    if (!session.SetMultiplier(command.i6, mult_detail)) {
                        Log(("adaptive multiplier refused: " + mult_detail).c_str());
                    }
                    // Confirmed requested/effective/fallback state is sent
                    // only when the request changes, never per frame and never
                    // inferred by the engine from its own request.
                    session.SendStatus(pipe, session_id);
                }
                int set = 0;
                int generated = 0;
                float nr_ms = 0.0f;
                float sr_ms = 0.0f;
                float fg_ms = 0.0f;
                std::string process_detail;
                if (gpu_input) {
                    HANDLE texture = reinterpret_cast<HANDLE>(command.handles[0]);
                    HANDLE fence = reinterpret_cast<HANDLE>(command.handles[1]);
                    const bool ok =
                        texture && fence &&
                        session.ProcessGpu(texture, fence, command.gpu_fence_value,
                                           command.i3 != 0, process_detail, &set,
                                           &generated, &nr_ms, &sr_ms, &fg_ms);
                    if (texture) {
                        ::CloseHandle(texture);
                    }
                    if (fence) {
                        ::CloseHandle(fence);
                    }
                    if (!ok) {
                        Message error = brp::media::aiipc::Make(
                            MsgType::Error, session_id, command.frame_id);
                        error.i0 = 2;
                        std::snprintf(error.text, sizeof(error.text), "%s",
                                      process_detail.c_str());
                        WriteMessage(pipe, error);
                        Log(("GPU process failed: " + process_detail).c_str());
                        break;
                    }
                } else {
                    const int slot = command.i0;
                    if (slot < 0 || slot >= static_cast<int>(shm->slots) ||
                        !shm->slot_bytes) {
                        break;
                    }
                    const std::size_t bytes =
                        static_cast<std::size_t>(session.input_w) *
                        session.input_h * 4u;
                    if (shm->slot_bytes < bytes) {
                        break;
                    }
                    const auto* pixels =
                        reinterpret_cast<const std::uint8_t*>(shm) +
                        sizeof(brp::media::aiipc::ShmHeader) +
                        static_cast<std::size_t>(slot) * shm->slot_bytes;
                    std::memcpy(session.input.data(), pixels, bytes);
                    Message done = brp::media::aiipc::Make(
                        MsgType::InputDone, session_id, command.frame_id);
                    done.i0 = slot;
                    WriteMessage(pipe, done);
                    if (!session.Process(session.input, command.i3 != 0,
                                         command.i4 != 0, process_detail, &set,
                                         &generated, &nr_ms, &sr_ms, &fg_ms)) {
                        Message error = brp::media::aiipc::Make(
                            MsgType::Error, session_id, command.frame_id);
                        error.i0 = 2;
                        std::snprintf(error.text, sizeof(error.text), "%s",
                                      process_detail.c_str());
                        WriteMessage(pipe, error);
                        Log(("process failed: " + process_detail).c_str());
                        break;
                    }
                }
                session.RefreshStatus();
                const std::uint64_t qpc_result = brp::diag::QpcNow();
                const std::uint64_t output_seq = ++session.output_seq;
                Message pair = brp::media::aiipc::Make(MsgType::Pair, session_id,
                                                       command.frame_id);
                brp::media::aiipc::SetProtocol(
                    pair, session.negotiated_revision,
                    session.negotiated_capabilities);
                pair.i0 = set;
                pair.i1 = generated;
                pair.i2 = session.fg ? static_cast<int>(PairKind::FrameGeneration)
                                     : static_cast<int>(PairKind::SuperResolution);
                pair.i3 = session.nr_active ? 1 : 0;
                pair.i4 = session.nr_processing ? 1 : 0;
                pair.f0 = nr_ms;
                pair.f1 = sr_ms;
                pair.f2 = fg_ms;
                // Zero-based ordinal of this pair's output set. The number of
                // generated frames remains pair.i1/generated; generated frame
                // slots are 1..generated inside the pair handle array.
                const std::uint64_t pair_ordinal = output_seq - 1;
                pair.i5 = pair_ordinal <= 0x7fffffffull
                              ? static_cast<std::int32_t>(pair_ordinal)
                              : brp::media::aiipc::kUnavailableI32;
                std::int32_t flags = 0;
                if (correlation) {
                    flags |= brp::media::aiipc::kPairCorrelationValid;
                }
                if (session.status_enabled) {
                    flags |= brp::media::aiipc::kPairStatusValid |
                             brp::media::aiipc::kPairFallbackValid;
                    if (session.effective_multiplier > 0) {
                        flags |= brp::media::aiipc::kPairEffectiveValid;
                    }
                }
                pair.i6 = flags;
                if (correlation) {
                    brp::media::aiipc::SetPairCorrelation(
                        pair, pair_id, output_seq, source_session, qpc_submit,
                        qpc_receive, qpc_result);
                }
                if (session.status_enabled) {
                    brp::media::aiipc::SetPairStatus(
                        pair, session.requested_multiplier,
                        session.effective_multiplier, session.max_multiplier,
                        session.active_multiplier, session.fallback_flags,
                        session.pipeline_mode, flags, session.status_seq,
                        brp::diag::QpcNow());
                }
                if (!WriteMessage(pipe, pair)) {
                    // The pair never reached the engine. Return the output set
                    // instead of leaking its free-set bit until shutdown.
                    if (session.fg) {
                        session.free_sets = brp::media::aiipc::MarkOutputSetFree(
                            session.free_sets, set,
                            session.fg->output_set_count());
                    }
                    break;
                }
                break;
            }
            default:
                break;
        }
    }
    LogMemory(session.device, "pre-shutdown");
    Log("shutdown");
    Message bye = brp::media::aiipc::Make(MsgType::Bye, session_id);
    WriteMessage(pipe, bye);
    ::UnmapViewOfFile(shm);
    ::CloseHandle(mapping);
    ::DisconnectNamedPipe(pipe);
    ::CloseHandle(pipe);
    if (main_process) {
        ::CloseHandle(main_process);
    }
    if (g_log != INVALID_HANDLE_VALUE) {
        ::CloseHandle(g_log);
    }
    ::timeEndPeriod(1);
    return 0;
}
