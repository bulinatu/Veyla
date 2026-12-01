#include "media/ai_worker_ipc.h"
#include "media/amd_fsr.h"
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
        _snwprintf_s(line, std::size(line), _TRUNCATE, L"adapter=%ls vendor=0x%04X",
                     desc.Description, desc.VendorId);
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
               const std::wstring& fsr_dir, std::string& detail) {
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
        if (!CreateNvidiaDevice(&device, &context, detail)) {
            return false;
        }
        // NR is an external worker process and does not touch the NGX/D3D
        // feature objects, so initialize it concurrently with SR/FG. This cuts
        // the serial startup path by roughly the NR worker launch time.
        std::future<bool> nr_future;
        if (init.i10 != 0) {
            brp::media::NvDlssnr::Options options;
            options.style = std::clamp(init.i11, 0, 2);
            options.intensity = init.f0;
            options.local_tone = init.f1;
            options.local_structure = init.f2;
            options.skin_structure = init.f3;
            options.work_scale = init.f4 > 0.0f ? init.f4 : 1.0f;
            options.passes = std::max(1, init.i12);
            nr = std::make_unique<brp::media::NvDlssnr>();
            const std::wstring dir = nr_dir;
            const int width = input_w;
            const int height = input_h;
            nr_future = std::async(std::launch::async, [this, dir, width, height, options]() {
                std::string nr_detail;
                if (!nr->Start((std::filesystem::path(dir) / L"nvngx.dll").wstring(), dir,
                               width, height, options, nr_detail)) {
                    Log(("NR unavailable: " + nr_detail).c_str());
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
        } else {
            sr = std::make_unique<brp::media::NvDlssSr>();
            if (!sr->LoadRuntime(ngx_dir, detail)) {
                return false;
            }
            if (!sr->Initialize(device, context, sr_in_w, sr_in_h, sr_out_w, sr_out_h,
                                init.i6, init.i7, detail)) {
                return false;
            }
            if (init.i8 != 0) {
                fg = std::make_unique<brp::media::NvDlssFg>();
                if (!fg->Start(device, dlssg_dir, sr_out_w, sr_out_h, init.i9, detail,
                               sr->device12())) {
                    return false;
                }
                generated = fg->actual_generated();
                free_sets = (1u << fg->output_set_count()) - 1u;
            }
        }
        if (nr_future.valid()) {
            if (!nr_future.get()) {
                nr.reset();
            }
        }
        input.resize(static_cast<std::size_t>(input_w) * input_h * 4u);
        return true;
    }

    bool Process(const std::vector<std::uint8_t>& source, bool reset,
                 std::string& detail, int* set, int* generated_out, float* nr_ms,
                 float* sr_ms, float* fg_ms) {
        *nr_ms = 0.0f;
        *sr_ms = 0.0f;
        *fg_ms = 0.0f;
        const std::uint8_t* sr_input = source.data();
        if (nr) {
            const double started = NowMs();
            std::string nr_detail;
            if (nr->Process(source.data(), input_w, input_h, nr_out, nr_detail) &&
                nr_out.size() == source.size()) {
                sr_input = nr_out.data();
            } else {
                Log(("NR fallback: " + nr_detail).c_str());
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
    ::timeBeginPeriod(1);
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
    Session session;
    std::string detail;
    if (!session.Start(message, ngx_dir, nr_dir, dlssg_dir, fsr_dir, detail)) {
        Message error = brp::media::aiipc::Make(MsgType::Error, message.session);
        error.i0 = 1;
        std::snprintf(error.text, sizeof(error.text), "%s", detail.c_str());
        WriteMessage(pipe, error);
        Log(("init failed: " + detail).c_str());
        return 3;
    }

    Message ready = brp::media::aiipc::Make(MsgType::Ready, message.session);
    ready.i0 = session.sr_out_w;
    ready.i1 = session.sr_out_h;
    ready.i2 = session.generated;
    ready.i3 = session.fg ? 1 : 0;
    ready.i4 = 1;
    ready.i5 = session.nr ? 1 : 0;
    ready.i6 = 1;
    ready.i7 = session.fg ? session.fg->output_set_count()
                          : (session.fsr ? 1 : session.sr->output_slot_count());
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
    ready.i13 = session.use_fsr ? 1 : 0;
    if (!WriteMessage(pipe, ready)) {
        return 2;
    }
    {
        char line[160];
        std::snprintf(line, sizeof(line), "ready fsr=%d nr=%d sr_async=1",
                      session.use_fsr ? 1 : 0, session.nr ? 1 : 0);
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
                if (command.i0 >= 0 && command.i0 < 32) {
                    session.free_sets |= (1u << command.i0);
                }
                break;
            case MsgType::Frame: {
                const int slot = command.i0;
                if (slot < 0 || slot >= static_cast<int>(shm->slots) ||
                    !shm->slot_bytes) {
                    break;
                }
                const std::size_t bytes = static_cast<std::size_t>(session.input_w) *
                                          session.input_h * 4u;
                if (shm->slot_bytes < bytes) {
                    break;
                }
                const auto* pixels = reinterpret_cast<const std::uint8_t*>(shm) +
                                     sizeof(brp::media::aiipc::ShmHeader) +
                                     static_cast<std::size_t>(slot) * shm->slot_bytes;
                std::memcpy(session.input.data(), pixels, bytes);
                Message done = brp::media::aiipc::Make(MsgType::InputDone,
                                                       session_id, command.frame_id);
                done.i0 = slot;
                WriteMessage(pipe, done);

                int set = 0;
                int generated = 0;
                float nr_ms = 0.0f;
                float sr_ms = 0.0f;
                float fg_ms = 0.0f;
                std::string process_detail;
                if (!session.Process(session.input, command.i3 != 0, process_detail,
                                     &set, &generated, &nr_ms, &sr_ms, &fg_ms)) {
                    Message error = brp::media::aiipc::Make(MsgType::Error, session_id,
                                                            command.frame_id);
                    error.i0 = 2;
                    std::snprintf(error.text, sizeof(error.text), "%s",
                                  process_detail.c_str());
                    WriteMessage(pipe, error);
                    Log(("process failed: " + process_detail).c_str());
                    break;
                }
                Message pair = brp::media::aiipc::Make(MsgType::Pair, session_id,
                                                       command.frame_id);
                pair.i0 = set;
                pair.i1 = generated;
                pair.i2 = session.fg ? static_cast<int>(PairKind::FrameGeneration)
                                     : static_cast<int>(PairKind::SuperResolution);
                pair.f0 = nr_ms;
                pair.f1 = sr_ms;
                pair.f2 = fg_ms;
                WriteMessage(pipe, pair);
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
