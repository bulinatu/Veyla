#include "shell/next_app.h"
#include "core/ai_selection.h"

#include "ai/dlss_fg.h"
#include "overlay/overlay_view.h"
#include "diagnostics/metrics.h"
#include "media/nv_dlss_sr.h"
#include "media/amd_fsr.h"
#include "media/amd_fsr_fg.h"
#include "media/ai_runtime.h"
#include "media/fg_proxy.h"
#include "media/nv_dlss_fg.h"
#include "media/nv_dlssnr.h"
#include "media/nr_async.h"
#include "media/ngx_state.h"
#include "media/nv_reflex.h"
#include "media/pipeline.h"
#include "media/rgba_scale.h"
#include "platform/win32_window.h"
#include "shell/settings_controls.h"
#include "streaming/streaming_service.h"
#include "ui/ui_renderer.h"

#include <windows.h>
#include <commdlg.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <netioapi.h>
#include <ws2tcpip.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <avrt.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace brp::next {
namespace {

std::wstring RenderTargetLabel(int target) {
    return target > 0 ? std::to_wstring(target) + L"p" : std::wstring(L"window");
}

constexpr float kTitleHeight = 40.0f;
constexpr float kSidebar = 224.0f;
constexpr float kSidebarCollapsed = 68.0f;
constexpr float kPad = 28.0f;
NextApp* g_hook_app = nullptr;

// Process-local VRAM, via the same DXGI accounting Windows exposes to Task
// Manager. LOCAL is dedicated VRAM; NON_LOCAL is the shared-memory segment.
// The two are logged separately because a WDDM counter can grow in one segment
// while the other stays flat.
struct VideoMemoryUsage {
    unsigned long long local = 0;
    unsigned long long non_local = 0;
};

VideoMemoryUsage ProcessVideoMemoryUsage(ID3D11Device* device) {
    VideoMemoryUsage usage;
    if (!device) {
        return usage;
    }
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi)))) {
        return usage;
    }
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgi->GetAdapter(&adapter))) {
        return usage;
    }
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
    if (FAILED(adapter.As(&adapter3))) {
        return usage;
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO local{};
    DXGI_QUERY_VIDEO_MEMORY_INFO non_local{};
    if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL,
                                                  &local))) {
        usage.local = local.CurrentUsage;
    }
    if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(
            0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &non_local))) {
        usage.non_local = non_local.CurrentUsage;
    }
    return usage;
}

void LogVideoMemory(const char* tag, ID3D11Device* device) {
    const VideoMemoryUsage usage = ProcessVideoMemoryUsage(device);
    LogPrintf(LogLevel::Info, "gpu-mem: %s local %llu MB non-local %llu MB", tag,
              usage.local / (1024ull * 1024ull),
              usage.non_local / (1024ull * 1024ull));
}

// DXGI's documented process-wide video-memory trim. Safe only once all
// features/resources that still need residency have been retired.
void TrimVideoMemory(ID3D11Device* device) {
    if (!device) {
        return;
    }
    Microsoft::WRL::ComPtr<IDXGIDevice3> dxgi;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi)))) {
        dxgi->Trim();
    }
}

// Diagnostic A/B switch for the NGX feature lifetime. Reuse is the default:
// the driver's feature allocations are not returned to DXGI between sessions,
// so recreating SR/FG on every reconnect is the suspected growth path.
bool NgxReuseEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("VEYLA_NGX_REUSE");
        return value == nullptr || value[0] == '\0' || std::atoi(value) != 0;
    }();
    return enabled;
}

// Diagnostic-only: skip every AI stage to attribute remaining GPU residency
// growth to the decode/session path rather than NGX. Never persisted and never
// used for a user-facing mode.
bool AiStagesDisabled() {
    static const bool disabled = [] {
        const char* value = std::getenv("VEYLA_AI_OFF");
        return value != nullptr && value[0] != '\0' && std::atoi(value) != 0;
    }();
    return disabled;
}

// The AI worker is the production path for the DLSS stack. The in-process
// path remains the fallback when the worker cannot start or dies mid-session.
bool AiWorkerRequested() {
    static const bool enabled = [] {
        const char* value = std::getenv("VEYLA_AI_WORKER");
        return value == nullptr || value[0] == '\0' || std::atoi(value) != 0;
    }();
    return enabled;
}

bool AiWorkerPrefetchRequested() {
    static const bool enabled = [] {
        const char* value = std::getenv("BRP_AI_PREFETCH");
        return value == nullptr || value[0] == '\0' || std::atoi(value) != 0;
    }();
    return enabled;
}

// Diagnostic-only isolation of the DLSS-G feature from DLSS SR. NR stays on.
bool FrameGenerationDisabledForDiag() {
    static const bool disabled = [] {
        const char* value = std::getenv("VEYLA_NGX_NO_FG");
        return value != nullptr && value[0] != '\0' && std::atoi(value) != 0;
    }();
    return disabled;
}

// Consoles stream one of a few fixed rates. Quantising the measured rate
// stops a 58-59.5 fps measurement from slowly shortening the output clock and
// dropping input frames; the step must match the producer, not the last
// second's average.
// NVIDIA's in-game overlay hooks D3D11/D3D12 and Present. It is useful on a
// desktop, but it is one more compositor inside a latency-sensitive stream and
// it can be disabled per application in NVIDIA App. Detect it so a stutter
// report can be matched to a machine-specific cause instead of guessing.
bool NvidiaOverlayLoaded() {
    // GetModuleHandleW is a loader-table lookup; a Toolhelp module snapshot
    // takes the loader lock and can deadlock while NGX spawns its worker
    // threads during startup. The overlay's known module names are enough.
    static const wchar_t* kModules[] = {
        L"nvspcap64.dll", L"nvspcap.dll", L"NvOverlay.dll",
        L"nvgfxoverlay.dll", L"NvCamera64.dll"};
    for (const wchar_t* name : kModules) {
        if (::GetModuleHandleW(name) != nullptr) {
            return true;
        }
    }
    return false;
}

double QuantizeSourceFps(double fps) {
    if (fps >= 50.0) {
        return 60.0;
    }
    if (fps >= 27.0) {
        return 30.0;
    }
    if (fps >= 22.0) {
        return 24.0;
    }
    return std::clamp(fps, 24.0, 60.0);
}

// One source of truth for the NR parameters: the standalone NR worker and the
// NR stage inside the DLSS-G worker must see exactly the same values.
brp::media::NvDlssnr::Options NeuralOptionsFrom(const AiSettings& ai) {
    brp::media::NvDlssnr::Options options;
    options.style = std::clamp(ai.neural_style, 0, 2);
    options.intensity = std::clamp(ai.neural_intensity, 0, 9999) / 100.0f;
    options.local_tone = std::clamp(ai.neural_tone, 0, 9999) / 100.0f;
    options.local_structure = std::clamp(ai.neural_structure, 0, 9999) / 100.0f;
    options.skin_structure = std::clamp(ai.neural_skin, 0, 9999) / 100.0f;
    options.auto_mask = ai.neural_mask;
    options.ui_correction = ai.neural_ui;
    // Passes only exist with Boost (a work scale below 100 %); at full size the
    // worker runs one effective pass anyway, so do not ask it to allocate a
    // cascade that cannot be used.
    const bool boost = ai.neural_render && ai.neural_scale < 100;
    options.passes = std::clamp(boost ? ai.neural_passes : 1, 1, 9999);
    options.work_scale =
        std::clamp(ai.neural_render ? ai.neural_scale : 100, 1, 9999) / 100.0f;
    options.inject_fg_proxy = false;
    return options;
}

void HideNvidiaOverlay() {
    // The NVIDIA App overlay is a full-screen CEF window. It reappears when a
    // game-like window starts, so hide it while we own the stream surface.
    if (HWND overlay = ::FindWindowW(L"CEF-OSC-WIDGET", L"NVIDIA GeForce Overlay")) {
        ::ShowWindow(overlay, SW_HIDE);
    }
}
// Saved profiles are a convenience, not a library. Twelve keeps the list one
// glance long; the shell and the control centre both show "n / 12".
constexpr std::size_t kMaxProfiles = 12;

// Minimal JSON string escaping for the small events the bridge publishes.
std::string JsonEscape(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (const char ch : text) {
        if (ch == '"' || ch == '\\') {
            out += '\\';
            out += ch;
        } else if (static_cast<unsigned char>(ch) >= 0x20) {
            out += ch;
        }
    }
    return out;
}

// Type of the adapter that carries the default route. Wi-Fi and Ethernet need
// different bitrates: 100 Mbps over the air queues up in the access point and
// shows up as input delay, which is the one thing this app must not add.
int PingMs(const std::string& host) {
    IN_ADDR address{};
    if (::InetPtonA(AF_INET, host.c_str(), &address) != 1) {
        return -1;
    }
    HANDLE icmp = ::IcmpCreateFile();
    if (icmp == INVALID_HANDLE_VALUE) {
        return -1;
    }
    char payload[32] = {};
    unsigned char reply[sizeof(ICMP_ECHO_REPLY) + 32 + 8] = {};
    const DWORD count = ::IcmpSendEcho(icmp, address.S_un.S_addr, payload,
                                       sizeof(payload), nullptr, reply, sizeof(reply),
                                       1000);
    int ms = -1;
    if (count > 0) {
        const auto* echo = reinterpret_cast<const ICMP_ECHO_REPLY*>(reply);
        if (echo->Status == IP_SUCCESS) {
            ms = static_cast<int>(echo->RoundTripTime);
        }
    }
    ::IcmpCloseHandle(icmp);
    return ms;
}

std::string NetworkLinkName() {
    IN_ADDR dest{};
    dest.S_un.S_addr = 0x08080808;  // 8.8.8.8; used for routing only, no packet
    DWORD index = 0;
    if (::GetBestInterface(dest.S_un.S_addr, &index) != NO_ERROR || index == 0) {
        return "unknown";
    }
    MIB_IF_ROW2 row{};
    row.InterfaceIndex = static_cast<NET_IFINDEX>(index);
    if (::GetIfEntry2(&row) != NO_ERROR) {
        return "unknown";
    }
    if (row.Type == IF_TYPE_IEEE80211) {
        return "wifi";
    }
    if (row.Type == IF_TYPE_ETHERNET_CSMACD) {
        return "ethernet";
    }
    return "other";
}

std::wstring Widen(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int size = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (size <= 1) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(size - 1), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), size);
    return out;
}

std::wstring PathW(const std::filesystem::path& path) {
    return path.wstring();
}

Color Alpha(const Color& color, float alpha) {
    return Color{color.r, color.g, color.b,
                 static_cast<std::uint8_t>(std::clamp(alpha, 0.0f, 1.0f) * 255)};
}

const wchar_t* QualityLabel(int quality) {
    static const wchar_t* names[] = {L"Ultra Performance", L"Performance", L"Balanced",
                                     L"Quality", L"Ultra Quality", L"DLAA"};
    return names[std::clamp(quality, 0, 5)];
}

const wchar_t* ResolutionLabel(Resolution resolution) {
    switch (resolution) {
        case Resolution::Native: return L"Native";
        case Resolution::R1080: return L"1080p";
        case Resolution::R1440: return L"1440p";
        case Resolution::R2160: return L"2160p";
    }
    return L"Native";
}

const wchar_t* OverlayPositionLabel(int position) {
    static const wchar_t* names[] = {L"Top left", L"Top right", L"Bottom left",
                                     L"Bottom right"};
    return names[std::clamp(position, 0, 3)];
}

std::uint32_t RgbOf(const Color& color) {
    return (static_cast<std::uint32_t>(color.r) << 16) |
           (static_cast<std::uint32_t>(color.g) << 8) | color.b;
}
int OutputFps(const AppSettings& settings, int multiplier) {
    int fps = std::clamp(settings.streaming.fps, 24, 240);
    if (!settings.ai.frame_generation) {
        return fps;
    }
    if (settings.ai.fg_backend == AiBackend::DlssFg) {
        fps *= std::clamp(multiplier, 2, 6);
    } else if (settings.ai.fg_backend == AiBackend::FsrFg) {
        fps *= 2;
    }
    return fps;
}

// A 60 fps Remote Play container can carry a 30 fps game. For pacing and for
// the panel cap the nominal content rate matters, not the container rate.
int NominalContentFps(double value) {
    if (value >= 180.0) {
        return 240;
    }
    if (value >= 90.0) {
        return 120;
    }
    if (value >= 45.0) {
        return 60;
    }
    return 30;
}
std::wstring BackendLabel(AiBackend backend) {
    switch (backend) {
        case AiBackend::DlssFg: return L"DLSS-G";
        case AiBackend::NvidiaVfg: return L"NVIDIA VFG";
        case AiBackend::DlssSr: return L"DLSS SR";
        case AiBackend::Fsr: return L"FSR";
        case AiBackend::FsrFg: return L"FSR FG";
        default: return L"Off";
    }
}

std::string Narrow(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int size = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0,
                                           nullptr, nullptr);
    if (size <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, out.data(), size, nullptr,
                          nullptr);
    return out;
}

double SecondsNow() {
    using Clock = std::chrono::steady_clock;
    static const Clock::time_point start = Clock::now();
    return std::chrono::duration<double>(Clock::now() - start).count();
}

// Same steady_clock epoch as DecodedFrame::decoded_ms/source_ms.
double SteadyNowMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void DrawNavIcon(brp::ui::Renderer& renderer, Page page, float cx, float cy,
                 const Color& color) {
    const auto c = ToD2D(color);
    const float s = 8.0f;
    switch (page) {
        case Page::Home:
            renderer.Line({cx - s, cy - 1}, {cx, cy - s}, c, 1.4f);
            renderer.Line({cx, cy - s}, {cx + s, cy - 1}, c, 1.4f);
            renderer.StrokeRounded(Rect(cx - s + 1, cy - 1, cx + s - 1, cy + s), 2.0f,
                                   c, 1.4f);
            break;
        case Page::Console:
            renderer.StrokeRounded(Rect(cx - s, cy - s + 2, cx + s, cy + s - 2), 3.0f,
                                   c, 1.4f);
            renderer.FillCircle(cx - 4, cy, 1.4f, c);
            renderer.FillCircle(cx + 4, cy, 1.4f, c);
            break;
        case Page::Streaming:
            renderer.FillTriangle({cx - 4, cy - 7}, {cx - 4, cy + 7}, {cx + 7, cy}, c);
            break;
        case Page::AiVideo:
            renderer.Line({cx - s, cy}, {cx + s, cy}, c, 1.3f);
            renderer.Line({cx, cy - s}, {cx, cy + s}, c, 1.3f);
            renderer.Line({cx - 5, cy - 5}, {cx + 5, cy + 5}, c, 1.0f);
            renderer.Line({cx + 5, cy - 5}, {cx - 5, cy + 5}, c, 1.0f);
            break;
        case Page::Display:
            renderer.StrokeRounded(Rect(cx - s, cy - 6, cx + s, cy + 4), 2.0f, c, 1.4f);
            renderer.Line({cx - 4, cy + 8}, {cx + 4, cy + 8}, c, 1.4f);
            renderer.Line({cx, cy + 4}, {cx, cy + 8}, c, 1.4f);
            break;
        case Page::Overlay:
            renderer.StrokeRounded(Rect(cx - s, cy - s, cx + 3, cy + 3), 2.0f, c, 1.2f);
            renderer.StrokeRounded(Rect(cx - 3, cy - 3, cx + s, cy + s), 2.0f, c, 1.2f);
            break;
        case Page::Profiles:
            renderer.FillCircle(cx - 4, cy - 4, 3.0f, c);
            renderer.FillCircle(cx + 4, cy - 2, 2.6f, c);
            renderer.StrokeRounded(Rect(cx - 8, cy + 2, cx + 1, cy + 8), 4.0f, c, 1.2f);
            break;
        case Page::Diagnostics:
            renderer.Line({cx - s, cy}, {cx - 4, cy}, c, 1.4f);
            renderer.Line({cx - 4, cy}, {cx - 1, cy - 5}, c, 1.4f);
            renderer.Line({cx - 1, cy - 5}, {cx + 2, cy + 5}, c, 1.4f);
            renderer.Line({cx + 2, cy + 5}, {cx + 5, cy}, c, 1.4f);
            renderer.Line({cx + 5, cy}, {cx + s, cy}, c, 1.4f);
            break;
        case Page::Settings:
            renderer.StrokeCircle(cx, cy, 7.0f, c, 1.4f);
            renderer.FillCircle(cx, cy, 2.2f, c);
            for (int i = 0; i < 6; ++i) {
                const float a = static_cast<float>(i) * 3.14159265f / 3.0f;
                renderer.Line({cx + std::cos(a) * 7.0f, cy + std::sin(a) * 7.0f},
                              {cx + std::cos(a) * 9.0f, cy + std::sin(a) * 9.0f}, c, 1.2f);
            }
            break;
    }
}

bool PickFile(HWND owner, bool save, std::wstring& path, const wchar_t* filter) {
    wchar_t buffer[MAX_PATH * 2] = {};
    if (!path.empty()) {
        wcsncpy_s(buffer, path.c_str(), _TRUNCATE);
    }
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter = filter;
    dialog.lpstrFile = buffer;
    dialog.nMaxFile = static_cast<DWORD>(std::size(buffer));
    dialog.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST |
                   (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    const BOOL ok = save ? ::GetSaveFileNameW(&dialog) : ::GetOpenFileNameW(&dialog);
    if (!ok) {
        return false;
    }
    path = buffer;
    return true;
}

}  // namespace

NextApp::NextApp(bool engine_mode, unsigned short bridge_port)
    : engine_mode_(engine_mode), bridge_port_(bridge_port) {
    overlay_.SetActionHandler(
        [this](OverlayAction action) { HandleOverlayAction(action); });
    paths_ = AppPaths::Default();
    host_ = std::make_unique<AppHost>(paths_);
    fg_timer_ = ::CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
}

NextApp::~NextApp() {
    StopAiWorker();
    StopNr();
    StopDlssFg();
    StopDlssFgDx12();
    StopFsrFg();
    if (fg_timer_) {
        ::CloseHandle(fg_timer_);
        fg_timer_ = nullptr;
    }
    if (decode_context_) {
        decode_context_->Release();
        decode_context_ = nullptr;
    }
    if (decode_device_) {
        decode_device_->Release();
        decode_device_ = nullptr;
    }
}

bool NextApp::CreateDecodeDevice() {
    // One device for d3d11va, the video processor and the stream presenter.
    // VIDEO_SUPPORT lets FFmpeg create its decoder and video-processor
    // interfaces on this device; multithread protection lets the decode thread
    // and the presentation thread share the immediate context.
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#if defined(_DEBUG)
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got{};
    HRESULT hr = ::D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
        static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &decode_device_, &got,
        &decode_context_);
    if (FAILED(hr)) {
        LogPrintf(LogLevel::Warning, "[decode] shared device unavailable: 0x%08lX",
                  static_cast<unsigned long>(hr));
        decode_device_ = nullptr;
        decode_context_ = nullptr;
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D11Multithread> multithread;
    if (SUCCEEDED(decode_device_->QueryInterface(IID_PPV_ARGS(&multithread)))) {
        multithread->SetMultithreadProtected(TRUE);
    }
    return true;
}

bool NextApp::AiWorkerGpuInputWanted() const {
    // Shared-texture input is now the default for the supported 1080p/1440p
    // DLSS SR + DLSS-G path. A 30 s real PS5 run submitted 1257 frames with
    // 1235 GPU inputs, no worker restart and no transport fallback. Set
    // BRP_AI_GPU_INPUT=0 to force the CPU shared-memory transport.
    const char* env = std::getenv("BRP_AI_GPU_INPUT");
    const bool env_disabled = env && std::atoi(env) == 0;
    return GpuInputBackendEligible(settings_.ai, system_.gpu.nvidia,
                                   system_.dlss_sr, system_.dlss_fg,
                                   settings_.video.render_target, env_disabled);
}

bool NextApp::NeedsCpuPixels() const {
    // NR and FSR still consume tightly packed RGBA in system memory. The
    // DLSS SR + DLSS-G worker path can take the decoder's shared texture
    // directly, so it does not need a CPU readback.
    return AiNeedsCpuPixels(settings_.ai,
                            AiWorkerEnabled() && AiWorkerGpuInputWanted());
}

void NextApp::ApplyReflex() {
    const int mode = std::clamp(settings_.video.reflex, 0, 2);
    if (mode <= 0) {
        if (reflex_ && reflex_applied_ > 0 && reflex_device_) {
            std::string detail;
            reflex_->SetMode(static_cast<IUnknown*>(reflex_device_), 0, detail);
        }
        reflex_applied_ = -1;
        reflex_device_ = nullptr;
        return;
    }
    if (reflex_failed_) {
        return;
    }
    // The active watch surface owns presentation. The D3D11 presenter is only
    // the fallback when the DX12 surface could not be created.
    IUnknown* device = nullptr;
    if (stream_dx12_ && stream_dx12_->ready()) {
        device = stream_dx12_->device();
    } else if (stream_presenter_) {
        device = stream_presenter_->device();
    }
    if (!device) {
        return;
    }
    if (!reflex_) {
        reflex_ = std::make_unique<brp::media::NvReflex>();
    }
    if (!reflex_->available()) {
        std::string detail;
        if (!reflex_->Load(detail)) {
            reflex_failed_ = true;
            Toast(L"Reflex: " + Widen(detail), true);
            return;
        }
    }
    if (reflex_applied_ == mode && reflex_device_ == device) {
        return;
    }
    std::string detail;
    if (!reflex_->EnableMarkers(device, mode == 2, detail)) {
        reflex_failed_ = true;
        Toast(L"Reflex: " + Widen(detail), true);
        return;
    }
    reflex_applied_ = mode;
    reflex_device_ = device;
}

int NextApp::Run() {
    if (!Init()) {
        return 1;
    }
    // The presentation thread must not lose its vblank slot to background work.
    // Above-normal is enough to beat ordinary helpers without starving audio,
    // decode or the OS. The reference app does the same.
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    ::timeBeginPeriod(1);
    g_hook_app = this;
    keyboard_hook_ = ::SetWindowsHookExW(WH_KEYBOARD_LL, &NextApp::LowLevelKeyboardProc,
                                              ::GetModuleHandleW(nullptr), 0);
    if (engine_mode_) {
        // Headless shell: the Rust/GPUI window is the only UI. Start the
        // bridge and keep the legacy window hidden but alive for its message
        // pump, presenters and the stream surface.
        bridge_.Start(bridge_port_);
        ::ShowWindow(window_->hwnd(), SW_HIDE);
    } else {
        window_->Show();
    }
    if (settings_.general.check_updates &&
        std::getenv("VEYLA_NO_UPDATE") == nullptr) {
        const std::string repo = settings_.general.update_repo.empty()
                                     ? std::string("bulinatu/Veyla")
                                     : settings_.general.update_repo;
        update_.Check(repo, settings_.general.update_channel == 1, AppVersion());
    }
    HANDLE parent_watch = nullptr;
    if (engine_mode_) {
        if (const char* parent_pid = std::getenv("VEYLA_PARENT_PID")) {
            const DWORD pid = static_cast<DWORD>(std::strtoul(parent_pid, nullptr, 10));
            if (pid != 0) {
                parent_watch = ::OpenProcess(SYNCHRONIZE, FALSE, pid);
                if (parent_watch) {
                    LogPrintf(LogLevel::Info,
                              "[VEYLA_FIX][APP_LIFECYCLE_001] status=watchdog_active parent=%lu",
                              pid);
                }
            }
        }
    }
    while (!quit_ && window_->Pump()) {
        if (parent_watch &&
            ::WaitForSingleObject(parent_watch, 0) == WAIT_OBJECT_0) {
            LogPrintf(LogLevel::Info,
                      "[VEYLA_FIX][APP_LIFECYCLE_001] status=parent_exited");
            quit_ = true;
            break;
        }
        if (!watching_ && window_->ConsumeResize()) {
            Resize();
        }
        if (stream_window_ && stream_window_->ConsumeResize()) {
            ResizeStream();
        }
        now_ = SecondsNow();
        const auto wait_started = std::chrono::steady_clock::now();
        presenter_state_ = 4;
        last_fg_due_wait_ms_ = 0.0;
        if (watching_) {
            if (fg_covering_) {
                presenter_state_ = 4;
                // The generator owns presentation. Wake on a decoded frame
                // instead of polling: the wait returns immediately when the
                // decoder queues one, and the timeout only keeps the overlay
                // and window fit alive when the source is idle.
                if (streaming_) {
                    // WaitForFrame returns at once while frames are queued, so
                    // without a pause the loop spins until the next slot is due.
                    // The timer is at 1 ms (timeBeginPeriod), so this adds at most
                    // about one millisecond of pickup jitter.
                    presenter_state_ = 1;
                    const long long wait_qpc = brp::diag::QpcNow();
                    streaming_->WaitForFrame(4);
                    if (brp::diag::FrameDiagEnabled()) {
                        stream_frame_wait_.Add(
                            brp::diag::QpcDeltaMs(wait_qpc, brp::diag::QpcNow()));
                    }
                    // Buffer 0 pulls on every tick and consumes what arrived;
                    // the pause only exists for the phase-gated modes, where
                    // the loop would otherwise spin against the gate.
                    if (settings_.streaming.frame_buffer > 0) {
                        std::this_thread::sleep_for(std::chrono::microseconds(500));
                    }
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(4));
                }
            } else if (stream_dx12_ && !fg_pending_.empty()) {
                presenter_state_ = 2;
                fg_queue_max_ = std::max(fg_queue_max_, static_cast<int>(fg_pending_.size()));
                // Native DLSS-G has a generated frame due between inputs. The
                // high-resolution waitable timer sleeps almost to the deadline;
                // a short spin covers the last ~1.2 ms so Present lands on the
                // intended slot instead of one sleep quantum late.
                const double due = fg_pending_.front().due;
                const double wait_s = due - SecondsNow();
                const long long wait_qpc = brp::diag::QpcNow();
                constexpr double kSpinSeconds = 0.0012;
                if (wait_s > kSpinSeconds) {
                    const double sleep_s = wait_s - kSpinSeconds;
                    bool armed = false;
                    if (fg_timer_) {
                        LARGE_INTEGER relative{};
                        relative.QuadPart =
                            -static_cast<LONGLONG>(sleep_s * 10000000.0);
                        armed = ::SetWaitableTimer(fg_timer_, &relative, 0,
                                                   nullptr, nullptr, FALSE) != FALSE;
                        if (armed) {
                            ::WaitForSingleObject(fg_timer_, INFINITE);
                        }
                    }
                    if (!armed) {
                        std::this_thread::sleep_for(std::chrono::microseconds(
                            static_cast<long long>(sleep_s * 1000000.0)));
                    }
                }
                while (SecondsNow() < due - 0.0001) {
                    ::SwitchToThread();
                }
                if (brp::diag::FrameDiagEnabled()) {
                    const double waited_ms =
                        brp::diag::QpcDeltaMs(wait_qpc, brp::diag::QpcNow());
                    fg_due_wait_.Add(waited_ms);
                    last_fg_due_wait_ms_ = waited_ms;
                }
            } else if (stream_dx12_ && (dlss_fg_dx12_ || fsr_fg_dx12_)) {
                presenter_state_ = 1;
                // The output queue is empty; wake on the next decoded frame.
                // The generated surface presents unpaced, so waiting on the
                // swapchain's frame-latency object here would only spin.
                if (streaming_) {
                    const long long wait_qpc = brp::diag::QpcNow();
                    streaming_->WaitForFrame(4);
                    if (brp::diag::FrameDiagEnabled()) {
                        stream_frame_wait_.Add(
                            brp::diag::QpcDeltaMs(wait_qpc, brp::diag::QpcNow()));
                    }
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(4));
                }
            } else if (ai_worker_active_) {
                presenter_state_ = 1;
                // The AI worker already owns the next frame while the previous
                // pair is on screen. If its output is ready, do not wait for a
                // decoded frame before queueing it; that wait was pure added
                // age. While work is in flight, poll at 1 ms.
                if (!ai_worker_have_output_) {
                    if (streaming_) {
                        streaming_->WaitForFrame(ai_worker_pending_ ? 1 : 2);
                    } else {
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                }
            } else if (streaming_ && !settings_.video.vsync) {
                presenter_state_ = 1;
                // Lowest-latency path: wake on the decoded frame itself and
                // present it right away. Waiting for the swapchain's
                // frame-latency object first made the pull happen on the vblank
                // grid, so a frame that arrived mid-interval waited up to a
                // full refresh before it was even picked up. Present() still
                // throttles when the flip queue is full, and Render() only
                // presents when something was actually drawn.
                const long long wait_qpc = brp::diag::QpcNow();
                streaming_->WaitForFrame(2);
                if (brp::diag::FrameDiagEnabled()) {
                    stream_frame_wait_.Add(
                        brp::diag::QpcDeltaMs(wait_qpc, brp::diag::QpcNow()));
                }
            } else if (stream_dx12_ && stream_dx12_->WaitForFrame(
                           static_cast<DWORD>(std::clamp(2000 / RefreshHz(), 8, 40)))) {
                presenter_state_ = 1;
                // vblank-aligned cadence on the DX12 surface
            } else if (ActivePresenter() && ActivePresenter()->frame_waitable()) {
                presenter_state_ = 1;
                // One iteration per vblank. A short timeout (the previous 8 ms)
                // made the loop run twice per refresh: the second pass presented
                // a backbuffer that had not been drawn, so every other vblank
                // showed a frame from two frames ago. That is exactly how a
                // perfectly decoded stream looks like it is skipping.
                const int hz = RefreshHz();
                const DWORD timeout =
                    static_cast<DWORD>(std::clamp(2000 / hz, 8, 40));
                ::WaitForSingleObject(ActivePresenter()->frame_waitable(), timeout);
            } else {
                // No waitable swapchain (old driver): Present(1) blocks on the
                // vblank, so a short sleep is only there to avoid a spin.
                presenter_state_ = 4;
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
            }
        }
        if (brp::diag::FrameDiagEnabled()) {
            last_loop_wait_ms_ = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - wait_started)
                                     .count();
            loop_wait_.Add(last_loop_wait_ms_);
        }
        // The wait may have slept or spun to a pair deadline. Render/Tick must
        // use the post-wait time, otherwise a due frame is rejected for one
        // extra loop iteration and reads as late.
        now_ = SecondsNow();
        const auto frame_started = std::chrono::steady_clock::now();
        probe_wait_ms_ = std::max(
            probe_wait_ms_,
            std::chrono::duration<double, std::milli>(frame_started - wait_started).count());
        Frame();
        probe_frame_ms_ = std::max(
            probe_frame_ms_,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frame_started)
                .count());
        if (!watching_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    }
    ::timeEndPeriod(1);
    if (parent_watch) {
        ::CloseHandle(parent_watch);
        parent_watch = nullptr;
    }
    bridge_.Stop();
    if (keyboard_hook_) {
        ::UnhookWindowsHookEx(keyboard_hook_);
        keyboard_hook_ = nullptr;
    }
    g_hook_app = nullptr;
    StopPadThread();
    StopNr();
    StopDlssFg();
    StopDlssFgDx12();
    StopFsrFg();
    overlay_.Destroy();
    video_frame_ = media::DecodedFrame{};
    if (streaming_) {
        streaming_->SetAudio(nullptr);
        streaming_->Disconnect();
    }
    audio_.Close();
    host_->Shutdown();
    return 0;
}

LRESULT CALLBACK NextApp::LowLevelKeyboardProc(int code, WPARAM wparam, LPARAM lparam) {
    if (code == HC_ACTION && (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN)) {
        const auto* info = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
        if (info && g_hook_app && g_hook_app->engine_mode_ &&
            g_hook_app->watching_ && info->vkCode == VK_F10) {
            // The DLSS-G presenter can hold the foreground instead of the
            // stream window; route F10 from either to the GPUI shell.
            const HWND foreground = ::GetForegroundWindow();
            DWORD foreground_pid = 0;
            if (foreground) {
                ::GetWindowThreadProcessId(foreground, &foreground_pid);
            }
            if (foreground_pid == ::GetCurrentProcessId() ||
                (g_hook_app->dlss_fg_ &&
                 g_hook_app->dlss_fg_->worker_pid() == foreground_pid)) {
                ::AllowSetForegroundWindow(ASFW_ANY);
                g_hook_app->bridge_.Publish("E overlay-toggle");
                return 1;
            }
        }
        if (info && g_hook_app && g_hook_app->overlay_pause_fg_ &&
            (info->vkCode == VK_ESCAPE || info->vkCode == VK_F10)) {
            // The GPUI control center is open but may not own the foreground
            // (the DLSS-G presenter is topmost). Route Esc/F10 to it and keep
            // the key away from the stream, so Esc never arms by accident.
            const HWND foreground = ::GetForegroundWindow();
            DWORD foreground_pid = 0;
            if (foreground) {
                ::GetWindowThreadProcessId(foreground, &foreground_pid);
            }
            if (foreground_pid == ::GetCurrentProcessId() ||
                (g_hook_app->dlss_fg_ &&
                 g_hook_app->dlss_fg_->worker_pid() == foreground_pid)) {
                g_hook_app->bridge_.Publish("E overlay-toggle");
                return 1;
            }
        }
        if (info && info->vkCode == VK_ESCAPE && g_hook_app &&
            g_hook_app->ShouldCaptureEsc()) {
            if (brp::Win32Window* window = g_hook_app->ActiveWindow()) {
                window->InjectKey(VK_ESCAPE);
            }
            return 1;
        }
    }
    return ::CallNextHookEx(nullptr, code, wparam, lparam);
}

bool NextApp::ShouldCaptureEsc() const {
    // Only steal Esc while the user is in, or arming, a session, and only when
    // the foreground window belongs to this process or to the DLSS-G worker.
    // Alt-Tabbing to another application keeps Esc there.
    if (overlay_pause_fg_) {
        // The GPUI control center owns the keyboard; Esc belongs to it.
        return false;
    }
    if (!watching_ && !disconnect_armed_) {
        return false;
    }
    const HWND foreground = ::GetForegroundWindow();
    if (!foreground) {
        return false;
    }
    DWORD pid = 0;
    ::GetWindowThreadProcessId(foreground, &pid);
    if (pid == ::GetCurrentProcessId()) {
        return true;
    }
    if (dlss_fg_ && dlss_fg_->worker_pid() == pid) {
        return true;
    }
    return false;
}
bool NextApp::Init() {
    window_ = std::make_unique<brp::Win32Window>();
    if (!window_->Create(L"Veyla", 1600, 900)) {
        return false;
    }
    presenter_ = std::make_unique<brp::Presenter>();
    CreateDecodeDevice();
    brp::PresenterConfig config;
    config.output_width = window_->width();
    config.output_height = window_->height();
    config.source_width = 1920;
    config.source_height = 1080;
    config.vsync = false;
    config.allow_tearing = true;
    config.hdr = false;
    if (!presenter_->Init(window_->hwnd(), config)) {
        return false;
    }
    renderer_ = std::make_unique<brp::ui::Renderer>();
    if (!renderer_->Init(presenter_->device())) {
        return false;
    }
    if (!renderer_->BindSwapchain(presenter_->backbuffer())) {
        return false;
    }
    presenter_->SetUpscaleMode(2);
    ApplyPresenterTarget();

    StartupReport report;
    const Status status = host_->Initialize(report);
    if (!status.ok()) {
        MessageBoxW(window_->hwnd(), Widen(status.message()).c_str(),
                    L"Veyla", MB_OK | MB_ICONERROR);
        return false;
    }
    settings_ = host_->Settings();
    ApplyEnhance();
    // Keep the one-line boot/system summary independent of the saved log
    // level. Applying Warning/Error before this line made a healthy engine
    // look like it had hung after "host initialized"; the summary is the
    // first thing support needs. The level is applied below, after the
    // summary, and then the Debug display list follows it.
    system_ = ProbeSystem();
    // A user can drop the extracted NeuralScreen folder into runtime-import.
    // Import is a merge, never an overwrite, and never runs for a folder that
    // already carries the marker. This keeps the restricted runtime out of the
    // installer while still giving users a guided, automatic install step.
    {
        std::string import_detail;
        if (brp::media::runtime::AutoImportAiRuntime(system_.exe_dir, import_detail)) {
            system_ = ProbeSystem();
            LogPrintf(LogLevel::Info, "[ai-runtime] %s", import_detail.c_str());
        } else if (system_.proxy_present || system_.nr_worker) {
            LogPrintf(LogLevel::Info, "[ai-runtime] %s", import_detail.c_str());
        }
    }
    // The proxy is loaded by veyla-ai-worker.exe, the process that owns NGX
    // and DLSS-G. Loading it here would create a second, unrelated proxy in
    // the engine and make the UI report MFG for the wrong process.
    if (system_.proxy_present && !system_.proxy_valid) {
        LogPrintf(LogLevel::Warning, "[next] AI runtime invalid: %s",
                  system_.proxy_error.c_str());
    } else if (system_.proxy_present) {
        LogPrintf(LogLevel::Info,
                  "[next] DLSS-G MFG runtime present (worker-owned; proxy %s)",
                  system_.proxy_valid ? "valid" : "invalid");
    }
    {
        const DisplayInfo* primary = nullptr;
        for (const DisplayInfo& display : system_.displays) {
            if (display.primary) {
                primary = &display;
                break;
            }
        }
        if (!primary && !system_.displays.empty()) {
            primary = &system_.displays.front();
        }
        const std::string log_level =
            std::string(ToString(settings_.advanced.log_level));
        const bool nvidia_overlay = NvidiaOverlayLoaded();
        LogPrintf(
            LogLevel::Info,
            "system: app=%s os=%s cpu=%s cores=%d ram=%lluMB gpu=%s "
            "vram=%lluMB driver=%s nvidia=%d amd=%d intel=%d displays=%d "
            "primary=%dx%d@%dHz dlss_sr=%d dlss_fg=%d mfg=%d nr=%d "
            "fsr_sr=%d fsr_fg=%d nv_overlay=%d log=%s",
            AppVersion().c_str(), system_.os.c_str(), system_.cpu.c_str(),
            system_.logical_cores,
            static_cast<unsigned long long>(system_.ram_mb),
            system_.gpu.name.c_str(),
            static_cast<unsigned long long>(system_.gpu.vram_mb),
            system_.gpu.driver.c_str(), system_.gpu.nvidia ? 1 : 0,
            system_.gpu.amd ? 1 : 0, system_.gpu.intel ? 1 : 0,
            static_cast<int>(system_.displays.size()),
            primary ? primary->width : 0, primary ? primary->height : 0,
            primary ? primary->refresh_hz : 0, system_.dlss_sr ? 1 : 0,
            system_.dlss_fg ? 1 : 0, system_.dlss_fg_multi ? 1 : 0,
            system_.nr_worker ? 1 : 0, system_.fsr_sr ? 1 : 0,
            system_.fsr_fg ? 1 : 0, nvidia_overlay ? 1 : 0, log_level.c_str());
        if (nvidia_overlay) {
            LogPrintf(LogLevel::Warning,
                      "[gpu] NVIDIA overlay is injected into Veyla; disable In-Game "
                      "Overlay for this app if frame pacing stutters");
        }
        if (auto* logger = dynamic_cast<Logger*>(host_->Log())) {
            logger->SetLevel(settings_.advanced.log_level);
        }
        if (CurrentLogLevel() <= LogLevel::Debug) {
            for (std::size_t i = 0; i < system_.displays.size(); ++i) {
                const DisplayInfo& display = system_.displays[i];
                LogPrintf(LogLevel::Debug,
                          "display[%d]: %s %s %dx%d@%dHz primary=%d",
                          static_cast<int>(i), Narrow(display.name).c_str(),
                          Narrow(display.device).c_str(), display.width,
                          display.height, display.refresh_hz,
                          display.primary ? 1 : 0);
            }
        }
    }
    if (AppVersion().find('-') == std::string::npos) {
        // A stable build reached the desktop: the beta rollback snapshot is no
        // longer needed.
        std::error_code backup_ec;
        std::filesystem::remove_all(
            std::filesystem::path(system_.exe_dir) / "_update_backup", backup_ec);
    }

    streaming_ = std::make_shared<StreamingService>(paths_.session_file,
                                                    paths_.legacy_settings);
    streaming_->Load();
    if (decode_device_ && decode_context_) {
        streaming_->SetExternalDevice(decode_device_, decode_context_);
        streaming_->SetCpuPixels(NeedsCpuPixels());
    }
    host_->Services().Set<IStreamingService>(
        std::static_pointer_cast<IStreamingService>(streaming_));
    {
        const session::Profile profile = streaming_->Profile();
        // The committed profile owns the active console. Preserve a legacy
        // settings address as a candidate for an explicit manual-host action;
        // it is never used just because the settings file changed.
        MigrateConsoleSettings(settings_.console, profile.host, profile.manual_host,
                               profile.use_manual_host);
        ApplyConsoleMirror(settings_.console, streaming_->ConsoleMirror());
        if (settings_.console.name.empty()) {
            settings_.console.name = profile.name;
        }
    }
    if (host_->Config()) {
        const Status saved = host_->Config()->Save(settings_);
        if (!saved.ok()) {
            LogPrintf(LogLevel::Warning,
                      "[next] could not persist console migration: %s",
                      saved.message().c_str());
        }
    }

    RefreshProfiles();
    Resize();
    started_ = SecondsNow();
    last_frame_ = started_;
    haptic_strength_.store(settings_.controller.rumble_strength);
    pad_rate_hz_.store(std::clamp(settings_.controller.poll_hz, 60, 1000));
    StartPadThread();
    if (std::getenv("BRP_NEXT_BENCH")) {
        bench_exit_ = true;
        StartBenchmark();
    }
    if (report.legacy_imported) {
        Toast(L"Legacy profile imported into the new configuration.");
    }
    return true;
}

void NextApp::Resize() {
    if (!window_ || !presenter_ || !renderer_) {
        return;
    }
    const int width = window_->width();
    const int height = window_->height();
    if (width <= 0 || height <= 0) {
        return;
    }
    renderer_->ReleaseTarget();
    presenter_->Resize(width, height);
    renderer_->BindSwapchain(presenter_->backbuffer());
    renderer_->ClearTextCache();
    scale_ = std::clamp(std::min(static_cast<float>(width) / 1600.0f,
                                 static_cast<float>(height) / 900.0f),
                        0.7f, 2.0f);
    logical_width_ = static_cast<float>(width) / scale_;
    logical_height_ = static_cast<float>(height) / scale_;
    renderer_->SetScale(scale_);
    window_->SetFrameMetrics(watching_ ? 0 : static_cast<int>(kTitleHeight * scale_),
                             watching_ ? 0 : static_cast<int>(370.0f * scale_));
    LogPrintf(LogLevel::Debug, "[next] window %dx%d scale %.3f logical %.1fx%.1f",
              width, height, scale_, logical_width_, logical_height_);
}

void NextApp::ResizeStream() {
    if (!watching_ || !stream_window_) {
        return;
    }
    const int width = stream_window_->width();
    const int height = stream_window_->height();
    if (width <= 0 || height <= 0) {
        return;
    }
    if (stream_dx12_) {
        stream_dx12_->Resize(width, height);
        redraw_needed_ = true;
        LogPrintf(LogLevel::Debug, "[next] stream window %dx%d (DX12)", width, height);
        return;
    }
    if (!stream_presenter_) {
        return;
    }
    stream_presenter_->Resize(width, height);
    ApplyTargetTo(stream_presenter_.get());
    ApplyEnhance();
    redraw_needed_ = true;
    LogPrintf(LogLevel::Debug, "[next] stream window %dx%d", width, height);
}

brp::Win32Window* NextApp::ActiveWindow() const {
    if (watching_ && stream_window_) {
        return stream_window_.get();
    }
    return window_.get();
}

brp::Presenter* NextApp::ActivePresenter() const {
    if (watching_) {
        return stream_presenter_.get();
    }
    return presenter_.get();
}

void NextApp::ApplyTargetTo(brp::Presenter* presenter) const {
    if (!presenter) {
        return;
    }
    presenter->SetUpscaleTarget(RenderTargetWidth(settings_.video.render_target),
                                RenderTargetHeight(settings_.video.render_target));
}

bool NextApp::PresentVsync() const {
    const bool worker_fg =
        ai_worker_active_ && ai_worker_ && ai_worker_->status().dlssg_active;
    if ((dlss_fg_dx12_ || fsr_fg_dx12_ || worker_fg) &&
        settings_.ai.frame_generation) {
        // The generated frame must land on its own deadline. On a 165/240 Hz
        // vblank grid a 120 fps pair is quantised into uneven 1/2-refresh
        // gaps; presenting the paced pair without vsync is visibly smoother.
        return false;
    }
    // Buffer 0 is the explicit lowest-latency mode: tearing beats waiting for
    // vblank. Vsync returns as soon as the user picks a real buffer.
    return settings_.video.vsync &&
           std::clamp(settings_.streaming.frame_buffer, 0, 3) > 0;
}

void NextApp::ApplyEnhance() {
    EnhanceParams enhance;
    enhance.active = settings_.video.sharpening > 0;
    enhance.sharpen = std::clamp(settings_.video.sharpening / 100.0f, 0.0f, 1.0f);
    if (presenter_) {
        presenter_->SetEnhance(enhance);
    }
    if (stream_presenter_) {
        stream_presenter_->SetEnhance(enhance);
    }
    if (stream_dx12_) {
        stream_dx12_->SetSharpening(settings_.video.sharpening);
    }
}

bool NextApp::EnsureStreamSurface() {
    if (!window_) {
        return false;
    }
    if (!stream_window_) {
        stream_window_ = std::make_unique<brp::Win32Window>();
        if (!stream_window_->Create(L"Veyla Stream", 1600, 900)) {
            stream_window_.reset();
            Toast(L"Cannot create the stream window", true);
            return false;
        }
        stream_window_->SetQuitOnDestroy(false);
        stream_window_->SetCloseHandler([this]() {
            if (watching_) {
                ToggleWatch(false);
            }
        });
        stream_window_->SetFrameMetrics(0, 0);
    }
    if (!stream_dx12_ && !stream_presenter_) {
        // Watch runs on the pure DX12 surface, including native DLSS-G.
        const bool want_dx12 = true;
        if (want_dx12) {
            auto dx12 = std::make_unique<brp::Dx12Video>();
            std::string detail;
            if (dx12->Init(stream_window_->hwnd(), stream_window_->width(),
                           stream_window_->height(), decode_device_, detail)) {
                stream_dx12_ = std::move(dx12);
                const int target = settings_.video.render_target;
                if (!stream_dx12_->SetRenderTarget(RenderTargetWidth(target),
                                                   RenderTargetHeight(target))) {
                    LogPrintf(LogLevel::Warning,
                              "[next] DX12 render target %dp rejected at creation",
                              target);
                }
                stream_dx12_->SetSharpening(settings_.video.sharpening);
                ApplyReflex();
                redraw_needed_ = true;
            } else {
                LogPrintf(LogLevel::Warning, "[next] DX12 surface unavailable: %s",
                          detail.c_str());
            }
        }
        if (!stream_dx12_) {
            auto presenter = std::make_unique<brp::Presenter>();
            brp::PresenterConfig config;
            config.output_width = stream_window_->width();
            config.output_height = stream_window_->height();
            config.source_width = 1920;
            config.source_height = 1080;
            config.vsync = PresentVsync();
            config.allow_tearing = !config.vsync;
            config.hdr = false;
            const bool shared = decode_device_ && decode_context_;
            const bool ok =
                shared ? presenter->InitWithDevice(stream_window_->hwnd(), config,
                                                   decode_device_, decode_context_)
                       : presenter->Init(stream_window_->hwnd(), config);
            if (!ok) {
                Toast(L"Cannot create the stream presenter", true);
                return false;
            }
            presenter->SetUpscaleMode(2);
            stream_presenter_ = std::move(presenter);
            ApplyTargetTo(stream_presenter_.get());
            ApplyEnhance();
            ApplyReflex();
            // The D3D11 fallback has no cross-API consumer fence. Use CPU RGBA
            // rather than sharing a decoder texture with a second queue.
            if (streaming_) {
                streaming_->SetCpuPixels(true);
            }
        }
    }

    // The stream opens on the display chosen in Video > Display (index clamped
    // to the enumerated list), not on whatever monitor the shell happens to be.
    RECT target{};
    bool have_target = false;
    if (settings_.display.monitor >= 0 &&
        settings_.display.monitor < static_cast<int>(system_.displays.size())) {
        target = system_.displays[static_cast<std::size_t>(settings_.display.monitor)].bounds;
        have_target = target.right > target.left && target.bottom > target.top;
    }
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!have_target &&
        !::GetMonitorInfoW(::MonitorFromWindow(window_->hwnd(), MONITOR_DEFAULTTONEAREST),
                           &monitor)) {
        return false;
    }
    if (!have_target) {
        target = monitor.rcMonitor;
    }
    if (settings_.display.fullscreen_on_play) {
        const int width = target.right - target.left;
        const int height = target.bottom - target.top;
        ::SetWindowPos(stream_window_->hwnd(), nullptr, target.left,
                       target.top, width, height,
                       SWP_NOZORDER | SWP_NOACTIVATE);
        if (!stream_window_->fullscreen()) {
            stream_window_->EnterFullscreen();
        }
        watch_fullscreen_ = true;
    } else {
        if (stream_window_->fullscreen()) {
            stream_window_->ExitFullscreen();
        }
        MONITORINFO work{};
        work.cbSize = sizeof(work);
        ::GetMonitorInfoW(::MonitorFromRect(&target, MONITOR_DEFAULTTONEAREST), &work);
        const int work_w = work.rcWork.right - work.rcWork.left;
        const int work_h = work.rcWork.bottom - work.rcWork.top;
        const int width = std::min(1600, work_w);
        const int height = std::min(900, work_h);
        const int x = work.rcWork.left + (work_w - width) / 2;
        const int y = work.rcWork.top + (work_h - height) / 2;
        ::SetWindowPos(stream_window_->hwnd(), HWND_TOP, x, y, width, height,
                       SWP_SHOWWINDOW);
        stream_window_->Show();
        ::SetForegroundWindow(stream_window_->hwnd());
        watch_fullscreen_ = false;
    }
    stream_window_->SetCursorHidden(true);
    ResizeStream();
    ::SetForegroundWindow(stream_window_->hwnd());
    return true;
}

void NextApp::Frame() {
    if (engine_mode_) {
        std::string command;
        while (bridge_.TakeCommand(command)) {
            HandleBridgeCommand(command);
        }
        if (bridge_status_at_ < 0.0 || now_ - bridge_status_at_ >= 0.25) {
            PublishBridgeStatus();
            bridge_status_at_ = now_;
        }
        if (publish_devices_) {
            PublishDevices();
            publish_devices_ = false;
        }
        if (publish_profiles_) {
            PublishProfiles();
            publish_profiles_ = false;
        }
    }
    ProbeIfNeeded(now_);
    if (bench_active_) {
        TickBenchmark();
    }
    if (streaming_) {
        streaming_->Poll();
        std::string link_advice;
        if (streaming_->TakeLinkAdvice(link_advice)) {
            Toast(Widen(link_advice), true);
        }
        if (watch_on_connect_ && streaming_->Connected()) {
            watch_on_connect_ = false;
            reconnect_attempts_ = 0;
            ToggleWatch(true);
        }
        if (watching_ && !streaming_->Connected()) {
            ToggleWatch(false);
            Toast(L"Stream ended", true);
        }
        const StreamSnapshot snapshot = streaming_->Snapshot();
        // A terminal failure is reported by StreamingService after it has
        // stopped the old transport/decoder. Clean the shell-owned audio, AI,
        // and stream state once, while leaving connect_requested_ true so the
        // existing auto-reconnect loop can make a clean attempt.
        if (!user_disconnect_ && snapshot.state == "failed" &&
            snapshot.message_seq != 0 &&
            snapshot.message_seq != handled_failure_seq_) {
            handled_failure_seq_ = snapshot.message_seq;
            CleanupFailedStream();
        }
        // A failed asynchronous session start (for example, the console still
        // releasing its previous Remote Play session) must not leave the AI
        // worker alive with old session ownership. It is restarted by the next
        // successful ConnectStream.
        if (ai_worker_active_ && !watching_ && !snapshot.connected &&
            !snapshot.connecting) {
            StopAiWorker();
        }
        const bool retry_allowed =
            snapshot.auto_retry ||
            (snapshot.failure.empty() && snapshot.state == "idle");
        if (snapshot.connected) {
            reconnect_at_ = -1.0;
            reconnect_attempts_ = 0;
        } else if (!bench_active_ && !user_disconnect_ && connect_requested_ &&
                   snapshot.has_credentials &&
                   (snapshot.state == "idle" || snapshot.state == "failed") &&
                   retry_allowed &&
                   settings_.console.auto_reconnect && reconnect_attempts_ < 5) {
            if (reconnect_at_ < 0.0) {
                reconnect_at_ = now_ + settings_.console.reconnect_delay_ms / 1000.0;
            } else if (now_ >= reconnect_at_) {
                reconnect_at_ = -1.0;
                ++reconnect_attempts_;
                ConnectStream();
            }
        }
    }
    if (presenter_ && (presenter_->device_lost() ||
                       (stream_presenter_ && stream_presenter_->device_lost()) ||
                       (stream_dx12_ && stream_dx12_->device_lost()))) {
        watching_ = false;
        have_frame_ = false;
        video_frame_ = media::DecodedFrame{};
        StopAiWorker();
        ai_worker_failed_ = true;
        StopDlssFg();
        StopDlssFgDx12();
        StopFsrFg();
        StopNr();
        streaming_->Disconnect();
        Toast(L"GPU device lost; restart the app", true);
    }
    HandlePinInput();
    const bool app_foreground = ::GetForegroundWindow() == ActiveWindow()->hwnd();
    const bool show_overlay =
        watching_ && app_foreground &&
        (settings_.overlay.enabled || (!engine_mode_ && overlay_control_) ||
         disconnect_armed_);
    if (std::getenv("BRP_OVERLAY_PROBE")) {
        std::fprintf(stderr, "[next] overlay show=%d watching=%d fg=%d active=%p foreground=%p\n",
                     show_overlay ? 1 : 0, watching_ ? 1 : 0, app_foreground ? 1 : 0,
                     reinterpret_cast<void*>(ActiveWindow()->hwnd()),
                     reinterpret_cast<void*>(::GetForegroundWindow()));
    }
    if (show_overlay) {
        const double interval =
            std::max(0.05, settings_.overlay.interval_ms / 1000.0);
        if (last_overlay_update_ < 0.0 || now_ - last_overlay_update_ >= interval) {
            BuildOverlayView();
            overlay_.Raise();
            last_overlay_update_ = now_;
        }
    } else {
        if (overlay_.visible()) {
            overlay_.Hide();
        }
        if (overlay_control_) {
            overlay_control_ = false;
        }
    }
    if (stats_at_ < 0.0 || now_ - stats_at_ >= 1.0) {
        const int shown = display_shown_.load();
        const double span = stats_at_ >= 0.0 ? std::max(0.001, now_ - stats_at_) : 1.0;
        display_rate_ = static_cast<int>(
            std::llround(static_cast<double>(shown - display_shown_last_) / span));
        display_shown_last_ = shown;
        cadence_p50_ = video_intervals_.Percentile(0.50);
        cadence_p99_ = video_intervals_.Percentile(0.99);
        loop_p99_ = loop_intervals_.Percentile(0.99);
        stats_at_ = now_;
        if (watching_ && stream_dx12_ && brp::diag::FrameDiagEnabled()) {
            LogFrameDelivery(span);
        }
        if (presenter_) {
            brp::Presenter* stats_presenter = ActivePresenter();
            const unsigned long long holds =
                stream_dx12_ ? stream_dx12_->refresh_holds()
                             : (stats_presenter ? stats_presenter->refresh_holds() : 0);
            refresh_holds_rate_ = static_cast<unsigned long long>(std::llround(
                static_cast<double>(holds >= refresh_holds_seen_
                                        ? holds - refresh_holds_seen_
                                        : 0) /
                span));
            refresh_holds_seen_ = holds;
            const unsigned refresh =
                stream_dx12_ ? stream_dx12_->present_refresh_count()
                             : (stats_presenter ? stats_presenter->present_refresh_count() : 0);
            const unsigned refreshes = refresh >= present_refresh_seen_
                                           ? refresh - present_refresh_seen_
                                           : 0;
            present_refresh_seen_ = refresh;
            // Measured scanout rate, not the value advertised by the monitor
            // (which can be 240 Hz while a game mode runs at 60).
            present_refresh_hz_ = static_cast<double>(refreshes) / span;
            if (std::getenv("BRP_NEXT_FRAME_PROBE")) {
                const StreamSnapshot probe =
                    streaming_ ? streaming_->Snapshot() : StreamSnapshot{};
                unsigned h7 = 0, h8 = 0, h9 = 0, h10 = 0, h16 = 0;
                if (hold_counts_[7] >= hold_seen_[7]) h7 = hold_counts_[7] - hold_seen_[7];
                if (hold_counts_[8] >= hold_seen_[8]) h8 = hold_counts_[8] - hold_seen_[8];
                if (hold_counts_[9] >= hold_seen_[9]) h9 = hold_counts_[9] - hold_seen_[9];
                if (hold_counts_[10] >= hold_seen_[10]) h10 = hold_counts_[10] - hold_seen_[10];
                if (hold_counts_[16] >= hold_seen_[16]) h16 = hold_counts_[16] - hold_seen_[16];
                hold_seen_ = hold_counts_;
                std::fprintf(stderr,
                             "[next] loop p50 %.2f p99 %.2f max %.2f  |  cadence p50 %.1f "
                             "p99 %.1f  |  scanout %.1f Hz  |  refresh holds %llu/s  |  "
                             "present q %d lag %.1f ms  |  "
                             "shown %d  |  content %.0f fps  |  holds 7:%u 8:%u 9:%u 10:%u 16:%u  |  sr submit %.2f ms  |  "
                             "sr cpu %.2f ms  |  dec %.2f/%.2f ms  |  "
                             "net jitter %.2f ms loss %.2f%% drops %d  |  queue %d  trim %+.3f%%  |  "
                             "wait max %.1f ms  frame max %.1f ms  |  age avg %.1f max %.1f ms  |  "
                             "input %.1f/%.1f ms  |  "
                             "nr %.1f ms  |  fg %.1f ms %dx drops %llu out %.0f fps\n",
                             loop_intervals_.Percentile(0.50), loop_p99_,
                             loop_intervals_.Max(), cadence_p50_, cadence_p99_,
                             present_refresh_hz_, refresh_holds_rate_,
                             stream_dx12_ ? stream_dx12_->present_queue()
                                          : (stats_presenter ? stats_presenter->present_queue() : 0),
                             stream_dx12_ ? stream_dx12_->present_lag_ms()
                                          : (stats_presenter ? stats_presenter->present_lag_ms() : 0.0),                             display_rate_,
                             content_fps_, h7, h8, h9, h10, h16,
                             dlss_sr_ ? dlss_sr_->last_ms() : 0.0, sr_cpu_ms_,
                             probe.decode_ms, probe.decode_ms_max,
                             probe.jitter_ms, probe.loss_percent, probe.decoder_drops,
                             playout_depth_, playout_trim_ * 100.0, probe_wait_ms_,
                             probe_frame_ms_, probe_age_n_ > 0 ? probe_age_sum_ / probe_age_n_ : 0.0,
                             probe_age_max_, nr_ms_,
                             streaming_ ? streaming_->InputResponseMs() : 0.0,
                             streaming_ ? streaming_->InputResponseAvgMs() : 0.0,
                             dlss_fg_ ? dlss_fg_->process_ms() : 0.0,
                             dlss_fg_ ? dlss_fg_->actual_multiplier() : 0,
                             dlss_fg_ ? dlss_fg_->dropped() : 0,
                             dlss_fg_ ? dlss_fg_->displayed_fps() : 0.0);
                probe_wait_ms_ = 0.0;
                probe_frame_ms_ = 0.0;
                probe_age_sum_ = 0.0;
                probe_age_max_ = 0.0;
                probe_age_n_ = 0;
            }
        }
    }
    if (!engine_mode_ || watching_) {
        Render();
    }
    const double delta = std::max(0.0, now_ - last_frame_);
    last_frame_ = now_;
    if (delta > 0.0 && delta < 1.0) {
        loop_intervals_.Add(delta * 1000.0);
    }
    if (auto* diagnostics = dynamic_cast<DiagnosticsCollector*>(host_->Diagnostics())) {
        diagnostics->AddFrame(delta * 1000.0, 0.0, 0.0, 0.0, 0.0);
        diagnostics->Tick(delta);
    }
    ++ui_frames_;
}

void NextApp::Render() {
    present_frame_ = false;
    const ThemeTokens& theme = ThemeFor(settings_.general.theme);
    if (watching_) {
        if (stream_dx12_) {
            const bool reflex_active =
                reflex_ && reflex_->markers_enabled();
            IUnknown* reflex_device =
                reflex_active ? stream_dx12_->device() : nullptr;
            if (reflex_active) {
                // Markers only: the driver sleep stage is intentionally not
                // used because it fights the waitable swapchain clock.
                reflex_->BeginFrame(reflex_device);
                reflex_->EndSimulation(reflex_device);
                reflex_->RenderSubmitStart(reflex_device);
            }
            PresentVideo();
            if (!present_frame_) {
                TickDlssFgDx12();
            }
            if (reflex_active) {
                reflex_->RenderSubmitEnd(reflex_device);
            }
            if (!present_frame_) {
                return;
            }
            if (capture_seq_remaining_ > 0) {
                static const std::string capture_dir =
                    (std::filesystem::temp_directory_path() / "veyla-capture").string();
                static const bool capture_dir_ready = [] {
                    std::error_code ec;
                    std::filesystem::create_directories(capture_dir, ec);
                    return true;
                }();
                (void)capture_dir_ready;
                char path[260] = {};
                std::snprintf(path, sizeof(path), "%s\\seq-%03d.bmp",
                              capture_dir.c_str(), capture_seq_index_);
                stream_dx12_->CaptureToBmp(path);
                ++capture_seq_index_;
                --capture_seq_remaining_;
            }
            if (reflex_active) {
                reflex_->PresentStart(reflex_device);
            }
            if (!stream_dx12_->Present(PresentVsync())) {
                ++present_lost_;
            }
            if (reflex_active) {
                reflex_->PresentEnd(reflex_device);
            }
            const double present_end = SecondsNow();
            if (last_present_end_ >= 0.0) {
                const double interval_ms =
                    (present_end - last_present_end_) * 1000.0;
                if (interval_ms > 0.0 && interval_ms < 1000.0) {
                    present_intervals_.Add(interval_ms);
                }
            }
            last_present_end_ = present_end;
            if (fg_anchor_pending_) {
                // The real frame is on screen now. Re-base the generated
                // frames on that moment so the 2x frame is exactly halfway
                // between the two real frames instead of drifting with the
                // pre-present processing time.
                fg_anchor_pending_ = false;
                if (fg_schedule_base_ >= 0.0) {
                    const double shift = SecondsNow() - fg_schedule_base_;
                    if (shift > 0.0) {
                        for (auto& pending : fg_pending_) {
                            pending.due += shift;
                        }
                    }
                    fg_schedule_base_ = -1.0;
                }
            }
            ActiveWindow()->set_hand_cursor(false);
            return;
        }
        brp::Presenter* video = ActivePresenter();
        const bool reflex_active =
            video && !fg_covering_ && reflex_ && reflex_->markers_enabled();
        ID3D11Device* reflex_device = reflex_active ? video->device() : nullptr;
        if (reflex_active) {
            // Markers only: NvAPI_D3D_Sleep is deliberately not called. The
            // legacy measurement showed the driver's sleep stage fights the
            // waitable swapchain (225 Hz, 56+ missed refreshes/s).
            reflex_->BeginFrame(reflex_device);
            reflex_->EndSimulation(reflex_device);
            reflex_->RenderSubmitStart(reflex_device);
        }
        PresentVideo();
        if (reflex_active) {
            reflex_->RenderSubmitEnd(reflex_device);
        }
        if (fg_covering_) {
            // The worker's window is the only visible surface. Presenting the
            // stream window here would cost a full-size DWM composition per
            // vblank.
            ActiveWindow()->set_hand_cursor(false);
            return;
        }
        if (!present_frame_) {
            // Nothing was drawn this tick (a repeated frame or an idle
            // decoder). Leave the last presented image on screen: presenting an
            // untouched backbuffer would flip in a stale frame.
            return;
        }
        // Video-only surface: no Direct2D pass, no UI composition.
        if (reflex_active) {
            reflex_->PresentStart(reflex_device);
        }
        video->PresentNow(PresentVsync());
        if (reflex_active) {
            reflex_->PresentEnd(reflex_device);
        }
        if (content_changed_) {
            content_changed_ = false;
            const unsigned refresh = ActivePresenter()->present_refresh_count();
            if (last_source_refresh_ != 0 && refresh > last_source_refresh_) {
                const unsigned delta =
                    std::clamp(refresh - last_source_refresh_, 1u, 31u);
                ++hold_counts_[delta];
                ++hold_total_;
            }
            last_source_refresh_ = refresh;
        }
        return;
    }
    const float clear[4] = {theme.background.r / 255.0f, theme.background.g / 255.0f,
                            theme.background.b / 255.0f, 1.0f};
    presenter_->Clear(clear);
    renderer_->BeginFrame();
    renderer_->FillLinearV(Rect(0, 0, logical_width_, logical_height_),
                           ToD2D(theme.background), ToD2D(theme.background_bottom));

    const auto& mouse = window_->mouse();
    WidgetInput input;
    input.x = static_cast<float>(mouse.x) / scale_;
    input.y = static_cast<float>(mouse.y) / scale_;
    input.down = mouse.down;
    input.clicked = window_->ConsumeClick();
    Widgets widgets(*renderer_, theme);
    widgets.Begin(input, now_);

    RenderTitleBar(widgets);
    RenderSidebar(widgets);
    switch (navigation_.Current()) {
        case Page::Home: RenderHome(widgets); break;
        case Page::Console: RenderConsole(widgets); break;
        case Page::Streaming: RenderStreaming(widgets); break;
        case Page::AiVideo: RenderAi(widgets); break;
        case Page::Display: RenderDisplay(widgets); break;
        case Page::Overlay: RenderOverlay(widgets); break;
        case Page::Profiles: RenderProfiles(widgets); break;
        case Page::Diagnostics: RenderDiagnostics(widgets); break;
        case Page::Settings: RenderSettings(widgets); break;
        case Page::About: RenderAboutPage(widgets); break;
    }

    if (disconnect_armed_ && !watching_) {
        const float bw = 680.0f;
        const float bh = 84.0f;
        const D2D1_RECT_F rect = Rect((logical_width_ - bw) * 0.5f, 54,
                                      (logical_width_ + bw) * 0.5f, 54 + bh);
        const Color color = theme.warning;
        renderer_->FillRounded(rect, 14.0f, ToD2D(theme.surface_alt));
        renderer_->StrokeRounded(rect, 14.0f, ToD2D(color), 1.4f);
        renderer_->Text(L"DISCONNECT ARMED", Rect(rect.left + 20, 64, rect.right - 20, 88),
                        13.0f, ToD2D(color), DWRITE_FONT_WEIGHT_BOLD);
        renderer_->Text(L"Press Esc again at any time, or click Disconnect.",
                        Rect(rect.left + 20, 88, rect.right - 20, 108), 11.0f,
                        ToD2D(theme.text_dim));
        if (widgets.Button(7791, Rect(rect.right - 300, 104, rect.right - 170, 130),
                           L"Disconnect")) {
            disconnect_armed_ = false;
            DisconnectStream();
        }
        if (widgets.Button(7792, Rect(rect.right - 160, 104, rect.right - 20, 130),
                           L"Cancel", false)) {
            disconnect_armed_ = false;
        }
    }

    if (now_ < toast_until_ && !toast_text_.empty()) {
        const float width = 460.0f;
        const D2D1_RECT_F rect = Rect((logical_width_ - width) * 0.5f,
                                      logical_height_ - 74.0f,
                                      (logical_width_ + width) * 0.5f,
                                      logical_height_ - 34.0f);
        const Color color = toast_error_ ? theme.error : theme.success;
        renderer_->FillRounded(rect, 10.0f, ToD2D(theme.surface_alt));
        renderer_->StrokeRounded(rect, 10.0f, ToD2D(color), 1.2f);
        renderer_->Text(toast_text_.c_str(), rect, 13.0f, ToD2D(theme.text),
                        DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    widgets.End();
    renderer_->EndFrame();
    presenter_->PresentNow(true);
    window_->set_hand_cursor(widgets.interactable_hovered());
}

float NextApp::PageHeader(Widgets& widgets, const wchar_t* eyebrow, const wchar_t* title,
                           const wchar_t* subtitle, const wchar_t* status, bool good) {
    const ThemeTokens& theme = widgets.Tokens();
    const float x = ContentX();
    const float w = ContentWidth();
    renderer_->Text(eyebrow, Rect(x, 52, x + w, 68), 10.0f, ToD2D(theme.accent),
                    DWRITE_FONT_WEIGHT_BOLD);
    renderer_->Text(title, Rect(x, 68, x + w - 220, 102), 26.0f, ToD2D(theme.text),
                    DWRITE_FONT_WEIGHT_SEMI_BOLD);
    renderer_->Text(subtitle, Rect(x, 102, x + w - 220, 122), 12.0f,
                    ToD2D(theme.text_dim));
    if (status) {
        widgets.StatusPill(Rect(x + w - 190, 76, x + w, 104), status,
                           good ? theme.success : theme.warning, true);
    }
    return 130.0f;
}
void NextApp::RenderTitleBar(Widgets& widgets) {
    const ThemeTokens& theme = widgets.Tokens();
    renderer_->FillRect(Rect(0, 0, logical_width_, kTitleHeight), ToD2D(theme.surface));
    renderer_->FillRect(Rect(0, kTitleHeight - 1, logical_width_, kTitleHeight),
                        ToD2D(theme.border));

    renderer_->FillRounded(Rect(12, 8, 36, 32), 7.0f, ToD2D(theme.accent));
    renderer_->Text(L"B", Rect(12, 8, 36, 32), 12.0f, ToD2D(theme.text),
                    DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    renderer_->Text(L"Veyla", Rect(46, 2, 220, 21), 12.5f,
                    ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
    renderer_->Text(L"NEXT  ·  2.7.3", Rect(46, 19, 220, 35), 9.0f,
                    ToD2D(theme.text_faint), DWRITE_FONT_WEIGHT_MEDIUM);

    const PageInfo* page = navigation_.Find(navigation_.Current());
    if (page) {
        const std::wstring crumb = Widen(page->group) + L"   /   " + Widen(page->title);
        renderer_->Text(crumb.c_str(), Rect(300, 0, logical_width_ - 560, kTitleHeight),
                        10.0f, ToD2D(theme.text_faint), DWRITE_FONT_WEIGHT_MEDIUM);
    }

    const float button = 36.0f;
    const float close_x = logical_width_ - 8.0f - button;
    const float max_x = close_x - button - 2.0f;
    const float min_x = max_x - button - 2.0f;
    const float theme_x = min_x - button - 8.0f;
    if (widgets.IconButton(9001, Rect(min_x, 4, min_x + button, kTitleHeight - 4),
                           L"\u2013")) {
        window_->Minimize();
    }
    if (widgets.IconButton(9002, Rect(max_x, 4, max_x + button, kTitleHeight - 4),
                           L"\u25A1", false, 13.0f)) {
        window_->ToggleMaximize();
    }
    if (widgets.IconButton(9003, Rect(close_x, 4, close_x + button, kTitleHeight - 4),
                           L"\u2715", true, 14.0f)) {
        window_->Close();
    }
    if (widgets.IconButton(9004, Rect(theme_x, 4, theme_x + button, kTitleHeight - 4),
                           settings_.general.theme == Theme::Dark ? L"\u263C"
                                                                  : L"\u263E",
                           false, 15.0f)) {
        settings_.general.theme =
            settings_.general.theme == Theme::Dark ? Theme::Light : Theme::Dark;
        Apply();
    }
    const StreamSnapshot snapshot =
        streaming_ ? streaming_->Snapshot() : StreamSnapshot{};
    const bool connected = snapshot.connected;
    const bool connecting = snapshot.connecting;
    const wchar_t* status = connected ? L"CONNECTED" : (connecting ? L"CONNECTING"
                                                                  : L"OFFLINE");
    const Color status_color = connected ? theme.success
                               : (connecting ? theme.warning : theme.text_faint);
    const float status_x = theme_x - 176.0f;
    renderer_->FillCircle(status_x + 5.0f, kTitleHeight * 0.5f, 3.5f,
                          ToD2D(status_color));
    renderer_->Text(status, Rect(status_x + 15.0f, 0, theme_x - 10.0f, kTitleHeight),
                    9.0f, ToD2D(status_color), DWRITE_FONT_WEIGHT_SEMI_BOLD);
}

void NextApp::RenderSidebar(Widgets& widgets) {
    const ThemeTokens& theme = widgets.Tokens();
    const float width = SidebarWidth();
    renderer_->FillRect(Rect(0, kTitleHeight, width, logical_height_),
                        ToD2D(theme.surface));
    renderer_->FillRect(Rect(width - 1, kTitleHeight, width, logical_height_),
                        ToD2D(theme.border));

    const D2D1_RECT_F collapse = Rect(10, kTitleHeight + 10, 40, kTitleHeight + 38);
    if (widgets.Button(9100, collapse, collapsed_ ? L">" : L"<", false)) {
        collapsed_ = !collapsed_;
    }

    float y = kTitleHeight + 52.0f;
    std::string last_group;
    int index = 0;
    for (const auto& page : navigation_.Pages()) {
        if (!collapsed_ && page.group != last_group) {
            last_group = page.group;
            widgets.Section(Rect(18, y, width - 14, y + 16),
                            Widen(page.group).c_str());
            y += 19.0f;
        }
        const D2D1_RECT_F item = Rect(8, y, width - 8, y + 34);
        const bool selected = navigation_.Current() == page.page;
        if (widgets.NavItem(9200 + index, item, Widen(page.title).c_str(), selected,
                            44)) {
            navigation_.Select(page.page);
        }
        DrawNavIcon(*renderer_, page.page, 26.0f, y + 17.0f,
                    selected ? theme.accent : theme.text_faint);
        y += 36.0f;
        ++index;
    }

    if (!collapsed_) {
        const StreamSnapshot snapshot =
            streaming_ ? streaming_->Snapshot() : StreamSnapshot{};
        const float card_top = logical_height_ - 132.0f;
        widgets.Card(Rect(12, card_top, width - 12, logical_height_ - 46));
        const bool connected = snapshot.connected;
        renderer_->FillCircle(24, card_top + 18, 3.5f,
                              ToD2D(connected ? theme.success : theme.text_faint));
        renderer_->Text(connected ? L"LIVE SESSION" : L"NO SESSION",
                        Rect(34, card_top + 8, width - 20, card_top + 30), 9.0f,
                        ToD2D(connected ? theme.success : theme.text_faint),
                        DWRITE_FONT_WEIGHT_BOLD);
        renderer_->TextEllipsis(
            snapshot.console_name.empty() ? L"Not connected"
                                          : Widen(snapshot.console_name).c_str(),
            Rect(18, card_top + 34, width - 20, card_top + 54), 11.5f,
            ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        wchar_t line[96] = {};
        const wchar_t* fg_label = L"native";
        if (settings_.ai.frame_generation) {
            if (settings_.ai.fg_backend == AiBackend::DlssFg) {
                fg_label = L"DLSS-G";
            } else if (settings_.ai.fg_backend == AiBackend::FsrFg) {
                fg_label = L"FSR-G";
            }
        }
        std::swprintf(line, 96, L"%d fps  |  %s", OutputFpsNow(), fg_label);
        renderer_->Text(line, Rect(18, card_top + 54, width - 20, card_top + 74),
                        9.5f, ToD2D(theme.text_faint), DWRITE_FONT_WEIGHT_MEDIUM);
        renderer_->Text(L"F10  control center", Rect(18, card_top + 72, width - 20,
                                                    card_top + 90),
                        9.0f, ToD2D(theme.accent), DWRITE_FONT_WEIGHT_MEDIUM);

        const std::string app_version = AppVersion();
        const std::wstring app_line = L"Veyla " + Widen(app_version);
        const bool beta = app_version.find('-') != std::string::npos;
        renderer_->Text(app_line.c_str(),
                        Rect(18, logical_height_ - 38, width - 14, logical_height_ - 22),
                        9.0f, ToD2D(theme.text_faint), DWRITE_FONT_WEIGHT_MEDIUM);
        renderer_->Text(beta ? L"beta release" : L"stable release",
                        Rect(18, logical_height_ - 22, width - 14, logical_height_ - 8),
                        8.5f, ToD2D(theme.text_faint));
    }
}
float NextApp::SidebarWidth() const {
    return collapsed_ ? kSidebarCollapsed : kSidebar;
}

float NextApp::ContentX() const { return SidebarWidth() + kPad; }

float NextApp::ContentWidth() const {
    return logical_width_ - ContentX() - kPad;
}

int NextApp::FgMultiplierCapFor(const AppSettings& s, double content_fps,
                                bool use_worker_status) const {
    int max_mult = system_.dlss_fg_multi ? 6 : 2;
    if (use_worker_status && ai_worker_active_ && ai_worker_) {
        const auto& worker = ai_worker_->status();
        if (worker.dlssg_active && worker.max_multiplier >= 2) {
            // Runtime negotiation is authoritative. A proxy that mapped but
            // did not arm reports max=2 and must not leave 4x/6x selectable.
            max_mult = std::clamp(worker.max_multiplier, 2, 6);
        }
    }
    const double measured =
        content_fps > 10.0 ? content_fps
                           : static_cast<double>(s.streaming.fps);
    const int source = NominalContentFps(measured);
    const int hz = RefreshHz();
    const int cap = std::clamp(hz / source, 2, max_mult);
    // Generated frames are presented on absolute deadlines, not forced onto a
    // whole-vblank divisor. Prefer the highest multiplier whose output still
    // fits the panel; this is what makes 4x at 144 Hz and 6x at 240 Hz
    // available instead of silently collapsing to 2x. The caller still clamps
    // to the user's explicit choice, and the runtime negotiates the real max.
    return std::clamp(cap, 2, max_mult);
}

int NextApp::FgMultiplierCap() const {
    return FgMultiplierCapFor(settings_, stream_unique_fps_);
}

int NextApp::EffectiveFgMultiplierFor(const AppSettings& s,
                                      double content_fps, bool live) const {
    const int cap = FgMultiplierCapFor(s, content_fps);
    int requested = s.ai.fg_multiplier;
    if (requested <= 0) {
        requested = live ? auto_fg_multiplier_ : 2;
    } else if (live && s.ai.adaptive && adaptive_fg_multiplier_ > 0) {
        requested = std::min(requested, adaptive_fg_multiplier_);
    }
    return std::clamp(std::min(std::clamp(requested, 2, 6), cap), 2, cap);
}

int NextApp::EffectiveFgMultiplier() const {
    return EffectiveFgMultiplierFor(settings_, stream_unique_fps_, true);
}

int NextApp::OutputFpsNow() const {
    const int source =
        stream_unique_fps_ > 10.0
            ? NominalContentFps(stream_unique_fps_)
            : std::clamp(settings_.streaming.fps, 24, 240);
    if (settings_.ai.frame_generation) {
        if (settings_.ai.fg_backend == AiBackend::DlssFg) {
            if (ai_worker_active_ && ai_worker_) {
                const auto& worker = ai_worker_->status();
                if (worker.dlssg_active && worker.effective_multiplier >= 2) {
                    return source * worker.effective_multiplier;
                }
            }
            return source * EffectiveFgMultiplier();
        }
        if (settings_.ai.fg_backend == AiBackend::FsrFg) {
            return source * 2;
        }
    }
    return source;
}

void NextApp::UpdateAutoFgMultiplier() {
    if (settings_.ai.fg_multiplier > 0) {
        auto_fg_candidate_ = 0;
        auto_fg_candidate_since_ = -1.0;
        return;
    }
    const double content =
        stream_unique_fps_ > 10.0 ? stream_unique_fps_ : content_fps_;
    if (content < 10.0) {
        return;
    }
    const int cap = FgMultiplierCapFor(settings_, content);
    const int want = std::clamp(content < 45.0 ? 4 : 2, 2, cap);
    if (want == auto_fg_multiplier_) {
        auto_fg_candidate_ = 0;
        auto_fg_candidate_since_ = -1.0;
        return;
    }
    if (auto_fg_candidate_ != want) {
        auto_fg_candidate_ = want;
        auto_fg_candidate_since_ = now_;
        return;
    }
    // Do not switch on a one-second dip or on a short pause menu. Two seconds
    // of stable content rate is enough to tell a 30 fps game from a 60 fps UI.
    if (auto_fg_candidate_since_ >= 0.0 &&
        now_ - auto_fg_candidate_since_ >= 2.0) {
        auto_fg_multiplier_ = want;
        auto_fg_candidate_ = 0;
        auto_fg_candidate_since_ = -1.0;
        LogPrintf(LogLevel::Info,
                  "[next] auto DLSS-G %dx (content %.0f fps, panel %d Hz)",
                  want, content, RefreshHz());
        if (ai_worker_active_ && ai_worker_ && settings_.ai.fg_multiplier == 0 &&
            ai_worker_->status().effective_multiplier != want) {
            RestartAiWorker();
        }
    }
}

void NextApp::UpdateAdaptiveFgMultiplier() {
    if (!settings_.ai.adaptive || settings_.ai.fg_multiplier <= 0) {
        adaptive_fg_multiplier_ = 0;
        adaptive_fg_requested_ = 0;
        adaptive_fg_bad_windows_ = 0;
        adaptive_fg_good_windows_ = 0;
        adaptive_fg_misses_seen_ = fg_deadline_misses_;
        adaptive_fg_last_check_ = 0.0;
        return;
    }
    const int requested = std::clamp(settings_.ai.fg_multiplier, 2, 6);
    if (adaptive_fg_requested_ != requested) {
        adaptive_fg_requested_ = requested;
        adaptive_fg_multiplier_ = requested;
        adaptive_fg_bad_windows_ = 0;
        adaptive_fg_good_windows_ = 0;
        adaptive_fg_last_change_ = SecondsNow();
    }
    if (adaptive_fg_multiplier_ == 0) {
        adaptive_fg_multiplier_ = requested;
    }
    if (!ai_worker_active_ || !ai_worker_ || !settings_.ai.frame_generation ||
        settings_.ai.fg_backend != AiBackend::DlssFg) {
        adaptive_fg_last_check_ = 0.0;
        return;
    }
    const double now = SecondsNow();
    if (adaptive_fg_last_check_ <= 0.0) {
        adaptive_fg_last_check_ = now;
        adaptive_fg_misses_seen_ = fg_deadline_misses_;
        return;
    }
    if (now - adaptive_fg_last_check_ < 2.0) {
        return;
    }
    if (fg_deadline_misses_ < adaptive_fg_misses_seen_) {
        adaptive_fg_misses_seen_ = fg_deadline_misses_;
    }
    const unsigned long long misses = fg_deadline_misses_ - adaptive_fg_misses_seen_;
    adaptive_fg_misses_seen_ = fg_deadline_misses_;
    adaptive_fg_last_check_ = now;
    // Two deadline misses in a two-second window is already 0.4% of a 240 Hz
    // output; require two consecutive bad windows before changing the runtime.
    if (misses >= 2) {
        ++adaptive_fg_bad_windows_;
        adaptive_fg_good_windows_ = 0;
    } else {
        adaptive_fg_bad_windows_ = 0;
        ++adaptive_fg_good_windows_;
    }
    if (adaptive_fg_bad_windows_ >= 2 && adaptive_fg_multiplier_ > 2 &&
        now - adaptive_fg_last_change_ > 6.0) {
        --adaptive_fg_multiplier_;
        adaptive_fg_bad_windows_ = 0;
        adaptive_fg_good_windows_ = 0;
        adaptive_fg_last_change_ = now;
        LogPrintf(LogLevel::Warning,
                  "[next] adaptive DLSS-G down to %dx after deadline misses",
                  adaptive_fg_multiplier_);
        if (ai_worker_active_ && ai_worker_) {
            ai_worker_->SetFgMultiplier(adaptive_fg_multiplier_);
        }
        return;
    }
    if (adaptive_fg_good_windows_ >= 10 &&
        adaptive_fg_multiplier_ < requested &&
        now - adaptive_fg_last_change_ > 20.0) {
        ++adaptive_fg_multiplier_;
        adaptive_fg_bad_windows_ = 0;
        adaptive_fg_good_windows_ = 0;
        adaptive_fg_last_change_ = now;
        LogPrintf(LogLevel::Info,
                  "[next] adaptive DLSS-G back up to %dx after stable pacing",
                  adaptive_fg_multiplier_);
        if (ai_worker_active_ && ai_worker_) {
            ai_worker_->SetFgMultiplier(adaptive_fg_multiplier_);
        }
    }
}

int NextApp::RefreshHz() const {
    if (!system_.displays.empty()) {
        const int count = static_cast<int>(system_.displays.size());
        const int index = std::clamp(settings_.display.monitor, 0, count - 1);
        const int hz = system_.displays[static_cast<std::size_t>(index)].refresh_hz;
        if (hz > 0) {
            return std::clamp(hz, 24, 240);
        }
    }
    if (settings_.display.refresh == FrameRate::F90) {
        return 90;
    }
    if (settings_.display.refresh == FrameRate::F120) {
        return 120;
    }
    if (settings_.display.refresh == FrameRate::F144) {
        return 144;
    }
    if (settings_.display.refresh == FrameRate::F165) {
        return 165;
    }
    if (settings_.display.refresh == FrameRate::F240) {
        return 240;
    }
    return 60;
}

void NextApp::RenderHome(Widgets& widgets) {
    const ThemeTokens& theme = widgets.Tokens();
    const float x = ContentX();
    const float w = ContentWidth();
    const StreamSnapshot snapshot =
        streaming_ ? streaming_->Snapshot() : StreamSnapshot{};

    const bool connected = snapshot.connected;
    PageHeader(widgets, L"OVERVIEW", L"Home",
               L"Session, pipeline and hardware at a glance",
               connected ? L"LIVE" : nullptr, true);

    const float gap = 14.0f;
    const float tile_w = (w - gap * 2.0f) / 3.0f;
    const float tile_y = 138.0f;
    const float tile_h = 104.0f;
    auto tile = [&](int index, const wchar_t* caption, const wchar_t* value,
                    const std::wstring& detail, const Color& color) {
        const float cx = x + (tile_w + gap) * index;
        widgets.Card(Rect(cx, tile_y, cx + tile_w, tile_y + tile_h));
        widgets.Section(Rect(cx + 16, tile_y + 12, cx + tile_w - 16, tile_y + 28),
                        caption);
        renderer_->TextEllipsis(value, Rect(cx + 16, tile_y + 32, cx + tile_w - 70,
                                            tile_y + 60),
                                18.0f, ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        renderer_->FillCircle(cx + tile_w - 26.0f, tile_y + 44.0f, 5.0f, ToD2D(color));
        renderer_->TextEllipsis(detail.c_str(),
                                Rect(cx + 16, tile_y + 66, cx + tile_w - 16, tile_y + 88),
                                10.5f, ToD2D(theme.text_faint));
    };
    tile(0, L"SESSION",
         snapshot.console_name.empty() ? L"No console" : Widen(snapshot.console_name).c_str(),
         connected ? (std::wstring(L"Connected  |  ") +
                      Widen(snapshot.console_address))
                   : L"Press Discover on the Console page",
         connected ? theme.success : theme.text_faint);
    const bool sr_on = settings_.ai.super_resolution;
    const bool dlaa = sr_on && (settings_.ai.sr_quality >= 5 ||
                                settings_.ai.sr_output == Resolution::R1080);
    const bool fg_on = settings_.ai.frame_generation;
    std::wstring pipeline = sr_on ? (dlaa ? L"DLAA" : L"DLSS SR") : L"Native";
    pipeline += L"  +  ";
    pipeline += fg_on ? (L"DLSS-G " + std::to_wstring(EffectiveFgMultiplier()) + L"x")
                      : L"No frame generation";
    tile(1, L"PIPELINE", pipeline.c_str(),
         std::to_wstring(OutputFpsNow()) + L" fps output  |  target " +
             RenderTargetLabel(settings_.video.render_target),
         fg_on ? theme.accent : theme.text_faint);
    wchar_t perf[160] = {};
    std::swprintf(perf, 160, L"%.1f / %.1f ms cadence  |  %.1f ms decode",
                  cadence_p50_, cadence_p99_, snapshot.decode_ms);
    tile(2, L"PERFORMANCE",
         (std::to_wstring(static_cast<int>(snapshot.source_fps)) + L" fps source").c_str(),
         connected ? perf : L"Waiting for a session", theme.accent);

    const float flow_y = 256.0f;
    const float flow_h = 118.0f;
    widgets.Card(Rect(x, flow_y, x + w, flow_y + flow_h));
    widgets.Section(Rect(x + 16, flow_y + 12, x + w - 16, flow_y + 28), L"ACTIVE PIPELINE");
    const float seg_gap = 18.0f;
    const float seg_w = (w - 32.0f - seg_gap * 3.0f) / 4.0f;
    const float seg_y = flow_y + 38.0f;
    const float seg_h = 62.0f;
    struct Step {
        const wchar_t* label;
        std::wstring value;
        std::wstring detail;
        bool active;
    };
    const Step steps[4] = {
        {L"DECODE", snapshot.connected && !snapshot.decoder.empty()
                            ? Widen(snapshot.decoder)
                            : L"idle",
         std::to_wstring(snapshot.source_width) + L"x" +
             std::to_wstring(snapshot.source_height),
         snapshot.connected},
        {L"SUPER RESOLUTION", sr_on ? (dlaa ? L"DLAA" : Widen(std::string(ToString(settings_.ai.sr_output))))
                                    : L"Off",
         sr_on ? L"NGX on the decoded frame" : L"presenter upscale", sr_on},
        {L"FRAME GENERATION",
         fg_on ? (L"DLSS-G " + std::to_wstring(EffectiveFgMultiplier()) + L"x") : L"Off",
         fg_on ? (std::to_wstring(OutputFpsNow()) + L" fps") : L"source cadence",
         fg_on},
        {L"PRESENT", (std::to_wstring(OutputFpsNow()) + L" fps").c_str(),
         window_ && window_->fullscreen() ? L"borderless fullscreen" : L"windowed",
         true},
    };
    for (int i = 0; i < 4; ++i) {
        const float cx = x + 16.0f + (seg_w + seg_gap) * i;
        renderer_->FillRounded(Rect(cx, seg_y, cx + seg_w, seg_y + seg_h), 10.0f,
                               ToD2D(theme.surface_alt));
        if (steps[i].active) {
            renderer_->StrokeRounded(Rect(cx, seg_y, cx + seg_w, seg_y + seg_h), 10.0f,
                                     ToD2D(Alpha(theme.accent, 0.35f)),
                                     1.0f);
        }
        renderer_->FillCircle(cx + 16.0f, seg_y + 16.0f, 4.0f,
                              ToD2D(steps[i].active ? theme.accent : theme.text_faint));
        renderer_->Text(steps[i].label, Rect(cx + 26, seg_y + 6, cx + seg_w - 10,
                                             seg_y + 26),
                        8.5f, ToD2D(theme.text_faint), DWRITE_FONT_WEIGHT_BOLD);
        renderer_->TextEllipsis(steps[i].value.c_str(),
                                Rect(cx + 12, seg_y + 26, cx + seg_w - 10, seg_y + 46),
                                12.5f, ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        renderer_->TextEllipsis(steps[i].detail.c_str(),
                                Rect(cx + 12, seg_y + 45, cx + seg_w - 10, seg_y + 60),
                                9.5f, ToD2D(theme.text_faint));
    }

    const float sys_y = 388.0f;
    const float sys_h = 142.0f;
    widgets.Card(Rect(x, sys_y, x + w, sys_y + sys_h));
    widgets.Section(Rect(x + 16, sys_y + 12, x + w - 16, sys_y + 28), L"SYSTEM");
    const float col = w / 3.0f;
    auto sys_col = [&](int index, const wchar_t* caption, const std::wstring& title,
                       const std::vector<std::wstring>& lines) {
        const float cx = x + 16.0f + col * index;
        renderer_->Text(caption, Rect(cx, sys_y + 38, cx + col - 24, sys_y + 54), 8.5f,
                        ToD2D(theme.text_faint), DWRITE_FONT_WEIGHT_BOLD);
        renderer_->TextEllipsis(title.c_str(), Rect(cx, sys_y + 56, cx + col - 24,
                                                   sys_y + 78),
                                13.0f, ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        float ly = sys_y + 82.0f;
        for (const auto& line : lines) {
            renderer_->TextEllipsis(line.c_str(), Rect(cx, ly, cx + col - 24, ly + 18),
                                    9.5f, ToD2D(theme.text_dim));
            ly += 18.0f;
        }
    };
    sys_col(0, L"OPERATING SYSTEM",
            Widen(system_.os).empty() ? L"Windows" : Widen(system_.os),
            {Widen(system_.cpu), std::to_wstring(system_.logical_cores) + L" logical cores",
             std::to_wstring(system_.ram_mb / 1024) + L" GB RAM"});
    sys_col(1, L"GRAPHICS",
            system_.gpu.present ? Widen(system_.gpu.name) : L"Not detected",
            {std::to_wstring(system_.gpu.vram_mb / 1024) + L" GB VRAM",
             system_.gpu.driver.empty() ? L"Driver unknown"
                                        : L"Driver " + Widen(system_.gpu.driver),
             system_.gpu.nvidia ? L"NVIDIA" : L"Non-NVIDIA"});
    std::wstring display_title = L"No display";
    if (!system_.displays.empty()) {
        display_title = std::to_wstring(system_.displays[0].width) + L"x" +
                        std::to_wstring(system_.displays[0].height) + L" @ " +
                        std::to_wstring(system_.displays[0].refresh_hz) + L" Hz";
    }
    sys_col(2, L"DISPLAY", display_title,
            {std::to_wstring(system_.displays.size()) + L" monitor(s)",
             L"Render target: " + RenderTargetLabel(settings_.video.render_target),
             window_ && window_->fullscreen() ? L"Fullscreen" : L"Windowed"});

    const float ai_y = 548.0f;
    widgets.Card(Rect(x, ai_y, x + w, ai_y + 168.0f));
    widgets.Section(Rect(x + 16, ai_y + 12, x + w - 240, ai_y + 28), L"AI CAPABILITIES");
    struct Capability {
        const wchar_t* title;
        bool available;
        const wchar_t* status;
        const wchar_t* detail;
    };
    const Capability caps[] = {
        {L"DLSS Super Resolution", system_.dlss_sr,
         system_.dlss_sr ? L"AVAILABLE" : L"MISSING", L"nvngx_dlss.dll"},
        {L"DLSS Frame Generation", system_.dlss_fg,
         system_.dlss_fg ? L"AVAILABLE" : L"MISSING",
         system_.dlss_fg_multi ? L"up to 6x" : L"2x"},
    };
    int available = 0;
    for (const auto& cap : caps) {
        available += cap.available ? 1 : 0;
    }
    renderer_->Text((std::to_wstring(available) + L" available").c_str(),
                    Rect(x + w - 220, ai_y + 12, x + w - 16, ai_y + 28), 9.5f,
                    ToD2D(theme.text_faint), DWRITE_FONT_WEIGHT_MEDIUM,
                    DWRITE_TEXT_ALIGNMENT_TRAILING);
    const float cap_gap = 10.0f;
    const int cap_count = static_cast<int>(sizeof(caps) / sizeof(caps[0]));
    const float cap_w = (w - 32.0f - cap_gap * (cap_count - 1)) / cap_count;
    const float cap_y = ai_y + 38.0f;
    for (int i = 0; i < cap_count; ++i) {
        const float cx = x + 16.0f + (cap_w + cap_gap) * i;
        const D2D1_RECT_F r = Rect(cx, cap_y, cx + cap_w, cap_y + 94.0f);
        renderer_->FillRounded(r, 10.0f, ToD2D(theme.surface_alt));
        renderer_->FillCircle(cx + 15.0f, cap_y + 18.0f, 4.0f,
                              ToD2D(caps[i].available ? theme.success : theme.warning));
        renderer_->TextEllipsis(caps[i].title, Rect(cx + 26, cap_y + 8, cx + cap_w - 10,
                                                   cap_y + 30),
                                10.5f, ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        renderer_->Text(caps[i].status, Rect(cx + 12, cap_y + 38, cx + cap_w - 10,
                                             cap_y + 54),
                        8.5f, ToD2D(caps[i].available ? theme.success : theme.warning),
                        DWRITE_FONT_WEIGHT_BOLD);
        renderer_->TextEllipsis(caps[i].detail, Rect(cx + 12, cap_y + 56, cx + cap_w - 10,
                                                     cap_y + 76),
                                8.5f, ToD2D(theme.text_faint));
    }
    renderer_->Text(L"Capabilities are file checks. DLSS SR and DLSS-G run in Watch.",
                    Rect(x + 16, ai_y + 142, x + w - 16, ai_y + 158), 9.0f,
                    ToD2D(theme.text_faint));

    const float actions_y = 730.0f;
    const float action_w = (w - 12.0f * 4.0f) / 5.0f;
    if (widgets.Button(9301, Rect(x, actions_y, x + action_w, actions_y + 38),
                       L"AI Video Engine")) {
        navigation_.Select(Page::AiVideo);
    }
    if (widgets.Button(9302, Rect(x + action_w + 12, actions_y,
                                  x + action_w * 2 + 12, actions_y + 38),
                       L"Profiles", false)) {
        navigation_.Select(Page::Profiles);
    }
    if (widgets.Button(9303, Rect(x + (action_w + 12) * 2, actions_y,
                                  x + action_w * 3 + 24, actions_y + 38),
                       L"Diagnostics", false)) {
        navigation_.Select(Page::Diagnostics);
    }
    if (widgets.Button(9304, Rect(x + (action_w + 12) * 3, actions_y,
                                  x + action_w * 4 + 36, actions_y + 38),
                       L"Settings", false)) {
        navigation_.Select(Page::Settings);
    }
    if (widgets.Button(9305, Rect(x + (action_w + 12) * 4, actions_y,
                                  x + action_w * 5 + 48, actions_y + 38),
                       L"About", false)) {
        navigation_.Select(Page::About);
    }
}
void NextApp::RenderConsole(Widgets& widgets) {
    const ThemeTokens& theme = widgets.Tokens();
    const float x = ContentX();
    const float w = ContentWidth();
    PageHeader(widgets, L"STREAMING", L"Console", L"Discovery, account, pairing and session control");

    const StreamSnapshot snapshot = streaming_ ? streaming_->Snapshot() : StreamSnapshot{};
    const session::Profile profile = streaming_ ? streaming_->Profile() : session::Profile{};
    Color state_color = theme.text_dim;
    if (snapshot.connected) {
        state_color = theme.success;
    } else if (snapshot.state == "connecting" || snapshot.pairing) {
        state_color = theme.warning;
    } else if (snapshot.state == "failed") {
        state_color = theme.error;
    }

    float y = 136.0f;
    widgets.Card(Rect(x, y, x + w, y + 180.0f));
    widgets.StatusPill(Rect(x + 18, y + 14, x + 150, y + 44),
                       Widen(snapshot.state).c_str(), state_color, true);
    widgets.StatusPill(Rect(x + w - 160, y + 14, x + w - 18, y + 44),
                       snapshot.has_credentials ? L"PAIRED" : L"NOT PAIRED",
                       snapshot.has_credentials ? theme.success : theme.warning, true);
    const std::wstring name = snapshot.console_name.empty()
                                  ? L"No console selected"
                                  : Widen(snapshot.console_name);
    renderer_->TextEllipsis(name.c_str(), Rect(x + 18, y + 50, x + w - 200, y + 78),
                            18.0f, ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
    renderer_->Text(snapshot.console_address.empty()
                        ? L"Address: not set"
                        : (L"Address: " + Widen(snapshot.console_address)).c_str(),
                    Rect(x + 18, y + 80, x + w - 200, y + 102), 11.5f,
                    ToD2D(theme.text_dim));
    renderer_->TextEllipsis(Widen(snapshot.message).c_str(),
                            Rect(x + 18, y + 104, x + w - 18, y + 126), 11.0f,
                            ToD2D(snapshot.connected ? theme.success : theme.text_dim));

    const float button_w = 158.0f;
    if (widgets.Button(2501, Rect(x + 18, y + 132, x + 18 + button_w, y + 170),
                       snapshot.discovering ? L"Searching..." : L"Discover", false,
                       !snapshot.discovering)) {
        const Status status = streaming_->StartDiscovery();
        if (!status.ok()) {
            Toast(Widen(status.message()), true);
        } else {
            Toast(L"Searching for consoles...");
        }
    }
    if (snapshot.connected) {
        if (widgets.Button(2502, Rect(x + 18 + button_w + 10, y + 132,
                                      x + 18 + button_w * 2 + 10, y + 170),
                           L"Disconnect", false)) {
            DisconnectStream();
        }
    } else {
        if (widgets.Button(2502, Rect(x + 18 + button_w + 10, y + 132,
                                      x + 18 + button_w * 2 + 10, y + 170),
                           L"Connect", true,
                           !snapshot.connecting && snapshot.has_credentials)) {
            ConnectStream();
        }
    }
    if (widgets.Button(2503, Rect(x + (button_w + 10) * 2 + 18, y + 132,
                                  x + (button_w + 10) * 2 + 138, y + 170),
                       L"Save session", false)) {
        const Status status = streaming_->SaveProfile();
        Toast(status.ok() ? L"Session saved" : Widen(status.message()), !status.ok());
    }
    if (snapshot.connected && !watching_) {
        if (widgets.Button(2504, Rect(x + (button_w + 10) * 3 + 18, y + 132,
                                      x + (button_w + 10) * 3 + 158, y + 170),
                           L"Watch stream")) {
            ToggleWatch(true);
        }
    }

    y += 194.0f;
    widgets.Card(Rect(x, y, x + w, y + 142.0f));
    widgets.Section(Rect(x + 18, y + 12, x + w - 18, y + 28), L"DISCOVERY");
    const auto candidates = streaming_ ? streaming_->Discovered() : std::vector<ConsoleCandidate>{};
    if (snapshot.discovering) {
        renderer_->Text(L"Broadcasting on the LAN; this takes about 1.5 s.",
                        Rect(x + 18, y + 40, x + w - 18, y + 66), 11.5f,
                        ToD2D(theme.text_dim));
    } else if (candidates.empty()) {
        renderer_->Text(L"No consoles found yet. Press Discover while the PS5 is awake.",
                        Rect(x + 18, y + 40, x + w - 18, y + 66), 11.5f,
                        ToD2D(theme.text_faint));
    } else {
        float cy = y + 38.0f;
        for (std::size_t i = 0; i < candidates.size() && i < 3; ++i) {
            const auto& console = candidates[i];
            const std::wstring line = Widen(console.name.empty() ? console.address
                                                                 : console.name) +
                                      L"  -  " + Widen(console.address);
            renderer_->TextEllipsis(line.c_str(), Rect(x + 18, cy, x + w - 200, cy + 26),
                                    12.5f, ToD2D(theme.text));
            if (widgets.Button(2510 + static_cast<int>(i),
                               Rect(x + w - 170, cy - 4, x + w - 18, cy + 28),
                               L"Use", false)) {
                SelectConsole(console);
            }
            cy += 32.0f;
        }
    }

    y += 156.0f;
    widgets.Card(Rect(x, y, x + w, y + 106.0f));
    widgets.Section(Rect(x + 18, y + 12, x + w - 18, y + 28), L"PSN ACCOUNT");
    renderer_->Text(profile.psn_numeric_id.empty()
                        ? L"No PSN account linked"
                        : (L"Linked: numeric id " + Widen(profile.psn_numeric_id)).c_str(),
                    Rect(x + 18, y + 38, x + w - 380, y + 62), 13.0f,
                    ToD2D(profile.psn_numeric_id.empty() ? theme.warning : theme.success),
                    DWRITE_FONT_WEIGHT_MEDIUM);
    if (widgets.Button(2520, Rect(x + w - 360, y + 34, x + w - 190, y + 72),
                       L"Open PSN login", false)) {
        std::string detail;
        const Status status = streaming_->OpenPsnLogin(detail);
        Toast(status.ok() ? L"Browser opened; sign in and copy the final URL"
                          : Widen(detail),
              !status.ok());
    }
    if (widgets.Button(2521, Rect(x + w - 180, y + 34, x + w - 18, y + 72),
                       L"Paste redirect", false)) {
        const std::wstring text = ClipboardText();
        if (text.empty()) {
            Toast(L"Clipboard is empty", true);
        } else {
            std::string detail;
            const Status status = streaming_->CompletePsnLogin(Narrow(text), detail);
            Toast(status.ok() ? L"PSN account linked" : Widen(detail), !status.ok());
        }
    }

    y += 120.0f;
    widgets.Card(Rect(x, y, x + w, y + 110.0f));
    widgets.Section(Rect(x + 18, y + 12, x + w - 18, y + 28), L"PAIRING PIN");
    const D2D1_RECT_F pin_rect = Rect(x + 18, y + 48, x + 238, y + 88);
    renderer_->FillRounded(pin_rect, 8.0f, ToD2D(theme.surface_alt));
    renderer_->StrokeRounded(pin_rect, 8.0f,
                            ToD2D(pin_focus_ ? theme.accent : theme.border), 1.2f);
    std::wstring pin_text = Widen(pin_);
    while (pin_text.size() < 8) {
        pin_text += L"_";
    }
    renderer_->Text(pin_text.c_str(), Rect(pin_rect.left + 12, pin_rect.top,
                                          pin_rect.right - 12, pin_rect.bottom),
                    16.0f, ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
    if (widgets.HitTarget(2523, pin_rect)) {
        pin_focus_ = true;
    }
    if (widgets.Button(2522, Rect(x + 252, y + 48, x + 420, y + 88), L"Pair",
                       true, pin_.size() == 8)) {
        try {
            const Status status = streaming_->Pair(static_cast<std::uint32_t>(
                std::stoul(pin_)));
            Toast(status.ok() ? L"Pairing..." : Widen(status.message()), !status.ok());
        } catch (...) {
            Toast(L"The PIN must be 8 digits", true);
        }
    }
    renderer_->Text((L"PS5: Settings > System > Remote Play > Link Device. "
                     + Widen(snapshot.pairing_message)).c_str(),
                    Rect(x + 18, y + 92, x + w - 18, y + 110), 10.5f,
                    ToD2D(theme.text_faint));

    y += 124.0f;
    widgets.Card(Rect(x, y, x + w, y + 124.0f));
    widgets.Section(Rect(x + 18, y + 12, x + w - 18, y + 28), L"STREAM");
    if (snapshot.connected) {
        wchar_t line[256] = {};
        std::swprintf(line, 256,
                      L"Source %.1f fps  |  decode %.2f ms  |  bitrate %.0f kbps  |  "
                      L"loss %.2f%%",
                      snapshot.source_fps, snapshot.decode_ms, snapshot.bitrate_kbps,
                      snapshot.loss_percent);
        renderer_->Text(line, Rect(x + 18, y + 38, x + w - 18, y + 64), 12.5f,
                        ToD2D(theme.success), DWRITE_FONT_WEIGHT_MEDIUM);
        const brp::PadState pad_state = pad_.snapshot();
        const std::wstring audio = audio_.is_open()
                                       ? L"Audio: " + Widen(audio_.device_name()) +
                                             L" (" +
                                             std::to_wstring(settings_.audio.buffer_ms) +
                                             L" ms)"
                                       : (audio_note_.empty() ? L"Audio: unavailable"
                                                              : audio_note_);
        renderer_->Text(audio.c_str(), Rect(x + 18, y + 66, x + w - 18, y + 88), 10.5f,
                        ToD2D(theme.text_dim));
        renderer_->Text((pad_state.connected
                             ? L"Controller: " + Widen(pad_state.name)
                             : L"Controller: not detected")
                            .c_str(),
                        Rect(x + 18, y + 88, x + w - 18, y + 110), 10.5f,
                        ToD2D(theme.text_dim));
    } else {
        renderer_->Text(L"Not streaming. Connect to start a real session; video then opens "
                        L"in the Watch view.",
                        Rect(x + 18, y + 38, x + w - 18, y + 66), 11.5f,
                        ToD2D(theme.text_faint));
    }
}
void NextApp::RenderStreaming(Widgets& widgets) {
    const ThemeTokens& theme = widgets.Tokens();
    const float x = ContentX();
    const float w = ContentWidth();
    PageHeader(widgets, L"STREAMING", L"Streaming", L"Transport, decoder, audio and input configuration");

    const StreamSnapshot snapshot =
        streaming_ ? streaming_->Snapshot() : StreamSnapshot{};
    const bool connected = snapshot.connected;
    const bool connecting = snapshot.connecting;
    widgets.Card(Rect(x, 138, x + w, 224));
    widgets.StatusPill(Rect(x + 18, 154, x + 150, 184),
                       connected ? L"CONNECTED" : (connecting ? L"CONNECTING"
                                                              : L"IDLE"),
                       connected ? theme.success
                                 : (connecting ? theme.warning : theme.text_faint),
                       true);
    renderer_->Text(connected ? L"Streaming service: live"
                              : L"Streaming service: waiting",
                    Rect(x + 166, 154, x + w - 18, 184), 13.0f, ToD2D(theme.text),
                    DWRITE_FONT_WEIGHT_MEDIUM);
    wchar_t stream_line[180] = {};
    std::swprintf(stream_line, 180, L"%dx%d @ %.1f fps  |  decode %.2f ms  |  %.0f kbps",
                  snapshot.source_width, snapshot.source_height, snapshot.source_fps,
                  snapshot.decode_ms, snapshot.bitrate_kbps);
    renderer_->Text(connected ? stream_line : L"Connect from the Console page to "
                                                L"start a session.",
                    Rect(x + 18, 188, x + w - 18, 212), 10.5f,
                    ToD2D(theme.text_faint));

    SettingsControls controls(widgets, settings_, system_, true);
    controls.Reset();
    float controls_y = 238.0f;
    if (stream_restart_pending_) {
        widgets.StatusPill(Rect(x, 232, x + 330, 262), L"RECONNECT REQUIRED",
                           theme.warning, true);
        renderer_->Text(L"Transport settings changed; reconnect from Console to apply.",
                        Rect(x + 342, 232, x + w, 262), 10.5f, ToD2D(theme.warning),
                        DWRITE_FONT_WEIGHT_MEDIUM);
        controls_y = 274.0f;
    }
    controls.Streaming(x, controls_y, w);
    if (controls.Changed()) {
        Apply();
    }
}

void NextApp::RenderAi(Widgets& widgets) {
    const ThemeTokens& theme = widgets.Tokens();
    const float x = ContentX();
    const float w = ContentWidth();
    int available = 0;
    available += system_.dlss_sr ? 1 : 0;
    available += system_.dlss_fg ? 1 : 0;
    available += system_.nr_worker ? 1 : 0;
    PageHeader(widgets, L"PROCESSING", L"AI Video Engine",
               L"Super resolution, frame generation and inference runtimes",
               available >= 2 ? L"READY" : L"LIMITED", available >= 2);

    const float gap = 10.0f;
    const float card_w = (w - gap * 2.0f) / 3.0f;
    auto capability_card = [&](int index, const wchar_t* title, const wchar_t* status,
                               bool good, const wchar_t* detail) {
        const float cx = x + (card_w + gap) * index;
        widgets.Card(Rect(cx, 138, cx + card_w, 214));
        renderer_->FillCircle(cx + 16, 156, 4.0f,
                              ToD2D(good ? theme.success : theme.warning));
        renderer_->TextEllipsis(title, Rect(cx + 28, 146, cx + card_w - 12, 168),
                                11.5f, ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        renderer_->Text(status, Rect(cx + 14, 176, cx + card_w - 12, 192), 8.5f,
                        ToD2D(good ? theme.success : theme.warning),
                        DWRITE_FONT_WEIGHT_BOLD);
        renderer_->TextEllipsis(detail, Rect(cx + 14, 192, cx + card_w - 12, 208), 9.0f,
                                ToD2D(theme.text_faint));
    };
    capability_card(0, L"DLSS Super Resolution", system_.dlss_sr ? L"AVAILABLE" : L"MISSING",
                    system_.dlss_sr, L"nvngx_dlss.dll");
    capability_card(1, L"DLSS Frame Generation", system_.dlss_fg ? L"AVAILABLE" : L"MISSING",
                    system_.dlss_fg,
                    system_.dlss_fg_multi ? L"NVIDIA native MFG (up to 6x)" : L"NVIDIA 2x");
    capability_card(2, L"Neural Rendering", system_.nr_worker ? L"AVAILABLE" : L"MISSING",
                    system_.nr_worker, L"ngx + DLSS NR");

    const float tab_y = 228.0f;
    const float tab_w = (w - 16.0f) / 3.0f;
    const wchar_t* tabs[] = {L"Super Resolution", L"Frame Generation", L"GPU & Memory"};
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F r = Rect(x + (tab_w + 8.0f) * i, tab_y,
                                   x + (tab_w + 8.0f) * i + tab_w, tab_y + 38);
        if (widgets.Button(9700 + i, r, tabs[i], ai_tab_ == i)) {
            ai_tab_ = i;
        }
    }

    widgets.Card(Rect(x, 280, x + w, logical_height_ - 28));
    SettingsControls controls(widgets, settings_, system_, true);
    controls.Reset();
    float end = 302.0f;
    if (ai_tab_ == 0) {
        end = controls.SuperResolution(x + 18, end, w - 36);
    } else if (ai_tab_ == 1) {
        end = controls.FrameGeneration(x + 18, end, w - 36);
    } else {
        end = controls.Gpu(x + 18, end, w - 36);
    }
    if (controls.Changed()) {
        Apply();
    }
    if (end < logical_height_ - 70) {
        renderer_->Text(ai_tab_ == 0
                            ? L"DLAA is native AA at the stream size. An SR upscale "
                              L"adds a readback before the generator."
                            : (ai_tab_ == 1
                                   ? L"2x is the clean cadence. 3x-6x use the SM86 "
                                     L"MFG runtime and land between display refreshes."
                                   : L"Inference runs on the adapter above. FP16 is "
                                     L"the validated path on this machine."),
                        Rect(x + 18, end + 6, x + w - 18, end + 26), 10.0f,
                        ToD2D(theme.text_faint));
    }
}
void NextApp::RenderDisplay(Widgets& widgets) {
    const ThemeTokens& theme = widgets.Tokens();
    const float x = ContentX();
    const float w = ContentWidth();
    PageHeader(widgets, L"PROCESSING", L"Display", L"Detected monitors, presentation and fullscreen behaviour");

    widgets.Card(Rect(x, 138, x + w, 310));
    widgets.Section(Rect(x + 18, 142, x + w - 18, 158), L"DETECTED DISPLAYS");
    float y = 168.0f;
    if (system_.displays.empty()) {
        renderer_->Text(L"No display reported by the OS.", Rect(x + 18, y, x + w - 18, y + 24),
                        12.0f, ToD2D(theme.text_faint));
    }
    for (std::size_t i = 0; i < system_.displays.size() && i < 3; ++i) {
        const auto& display = system_.displays[i];
        const std::wstring line =
            L"Display " + std::to_wstring(i + 1) + L": " + std::to_wstring(display.width) +
            L"x" + std::to_wstring(display.height) + L" @ " +
            std::to_wstring(display.refresh_hz) + L" Hz" +
            (display.primary ? L"  (primary)" : L"");
        renderer_->Text(line.c_str(), Rect(x + 18, y, x + w - 18, y + 26), 13.0f,
                        ToD2D(display.primary ? theme.text : theme.text_dim),
                        display.primary ? DWRITE_FONT_WEIGHT_SEMI_BOLD
                                        : DWRITE_FONT_WEIGHT_NORMAL);
        y += 28.0f;
    }
    renderer_->Text(L"These are the modes Windows reports for the current monitor.",
                    Rect(x + 18, y + 4, x + w - 18, y + 26), 10.5f,
                    ToD2D(theme.text_faint));

    widgets.Card(Rect(x, 332, x + w, 462));
    widgets.Section(Rect(x + 18, 346, x + w - 18, 362), L"PRESENTATION");
    SettingsControls controls(widgets, settings_, system_, true);
    controls.Reset();
    controls.Display(x + 18, 372, w - 36);
    if (controls.Changed()) {
        Apply();
    }
}

void NextApp::RenderOverlay(Widgets& widgets) {
    const ThemeTokens& theme = widgets.Tokens();
    const float x = ContentX();
    const float w = ContentWidth();
    PageHeader(widgets, L"WORKSPACE", L"Overlay", L"Independent statistics panel and live control center");

    const D2D1_RECT_F preview = Rect(x, 138, x + 540, 320);
    widgets.Card(preview);
    renderer_->FillRounded(Rect(preview.left + 18, preview.top + 18, preview.right - 18,
                                preview.bottom - 18),
                           10.0f, ToD2D(theme.background));
    renderer_->Text(L"CONTROL CENTER PREVIEW",
                    Rect(preview.left + 22, preview.top + 14,
                         preview.left + 280, preview.top + 34),
                    11.0f, ToD2D(theme.text_faint), DWRITE_FONT_WEIGHT_SEMI_BOLD);
    const float box_w = 220.0f;
    const float box_h = 96.0f;
    float ox = preview.left + 24;
    float oy = preview.top + 40;
    if ((settings_.overlay.position & 1) != 0) {
        ox = preview.right - box_w - 24;
    }
    if (settings_.overlay.position >= 2) {
        oy = preview.bottom - box_h - 20;
    }
    const Color panel = theme.surface_alt;
    renderer_->FillRounded(Rect(ox, oy, ox + box_w, oy + box_h), 8.0f,
                           ToD2D(Color{panel.r, panel.g, panel.b,
                                       static_cast<std::uint8_t>(
                                           std::clamp(settings_.overlay.opacity, 0.1f, 1.0f) *
                                           255)}));
    renderer_->StrokeRounded(Rect(ox, oy, ox + box_w, oy + box_h), 8.0f,
                            ToD2D(theme.accent), 1.0f);
    const StreamSnapshot snapshot =
        streaming_ ? streaming_->Snapshot() : StreamSnapshot{};
    wchar_t preview_fps[64] = {};
    std::swprintf(preview_fps, 64, L"%d fps", OutputFpsNow());
    renderer_->Text(preview_fps, Rect(ox + 12, oy + 8, ox + box_w - 12, oy + 34),
                    18.0f, ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
    std::swprintf(preview_fps, 64, L"source %.1f fps  |  %.2f ms decode",
                  snapshot.source_fps, snapshot.decode_ms);
    renderer_->Text(preview_fps, Rect(ox + 12, oy + 40, ox + box_w - 12, oy + 62),
                    10.0f, ToD2D(theme.text_dim));
    std::swprintf(preview_fps, 64, L"cadence %.1f / %.1f ms  |  F10 controls",
                  cadence_p50_, cadence_p99_);
    renderer_->Text(preview_fps, Rect(ox + 12, oy + 64, ox + box_w - 12, oy + 86),
                    9.5f, ToD2D(theme.text_faint));

    widgets.Card(Rect(x, 332, x + w, logical_height_ - 34));
    widgets.Section(Rect(x + 18, 346, x + w - 18, 362), L"OVERLAY BEHAVIOUR");
    SettingsControls controls(widgets, settings_, system_, true);
    controls.Reset();
    const float end = controls.Overlay(x + 18, 372, w - 36);
    if (controls.Changed()) {
        Apply();
    }
    renderer_->Text(L"F10 opens the interactive control center while streaming. Compact mode "
                    L"is click-through; the control center is mouse and keyboard driven.",
                    Rect(x, end + 4, x + w, end + 24), 10.5f, ToD2D(theme.text_faint));
}

void NextApp::RenderProfiles(Widgets& widgets) {
    const ThemeTokens& theme = widgets.Tokens();
    const float x = ContentX();
    const float w = ContentWidth();
    PageHeader(widgets, L"WORKSPACE", L"Profiles",
               L"Named configurations, presets and compatibility validation",
               profiles_.empty() ? L"NO PROFILES" : L"LOCAL",
               !profiles_.empty());

    const float action_w = 150.0f;
    if (widgets.Button(3101, Rect(x + w - action_w * 2 - 10, 76,
                                  x + w - action_w - 10, 106),
                       L"New from current", false)) {
        Profile created;
        const Status status = host_->Profiles()->Create(
            "Profile " + std::to_string(profiles_.size() + 1), settings_, created);
        if (status.ok()) {
            RefreshProfiles();
            Toast(L"Profile created");
        } else {
            Toast(Widen(status.message()), true);
        }
    }
    if (widgets.Button(3102, Rect(x + w - action_w, 76, x + w, 106), L"Import...",
                       false)) {
        std::wstring path;
        if (PickFile(window_->hwnd(), false, path,
                     L"Profile JSON\0*.json\0All files\0*.*\0")) {
            Profile imported;
            const Status status = host_->Profiles()->Import(Narrow(path), imported);
            if (status.ok() && host_->Profiles()->Save(imported).ok()) {
                RefreshProfiles();
                Toast(L"Profile imported");
            } else {
                Toast(Widen(status.message()), true);
            }
        }
    }

    widgets.Section(Rect(x, 136, x + w, 152), L"QUICK PRESETS");
    struct Preset {
        const wchar_t* name;
        const wchar_t* detail;
        AppSettings settings;
    };
    auto base = settings_;
    std::vector<Preset> presets;
    {
        AppSettings p = base;
        p.video.render_target = 0;
        p.ai.super_resolution = false;
        p.ai.frame_generation = false;
        presets.push_back({L"Native", L"No AI processing; lowest input latency", p});
    }
    {
        AppSettings p = base;
        p.video.render_target = 1440;
        p.video.vsync = true;
        p.ai.super_resolution = true;
        p.ai.sr_output = Resolution::R1440;
        p.ai.sr_quality = 3;
        p.ai.frame_generation = false;
        presets.push_back({L"1440p Sharp", L"DLSS SR to 1440p, no generator", p});
    }
    {
        AppSettings p = base;
        p.video.render_target = 1440;
        p.ai.super_resolution = false;
        p.ai.sr_model = "dlss";  // the pair: DLSS-G only ever runs with DLSS SR
        p.ai.frame_generation = true;
        p.ai.fg_backend = AiBackend::DlssFg;
        p.ai.fg_multiplier = 2;
        presets.push_back({L"1440p DLSS-G", L"DLSS-G 2x at 1440p", p});
    }
    {
        AppSettings p = base;
        p.video.render_target = 0;
        p.ai.super_resolution = false;
        p.ai.sr_model = "dlss";  // the pair: DLSS-G only ever runs with DLSS SR
        p.ai.frame_generation = true;
        p.ai.fg_backend = AiBackend::DlssFg;
        p.ai.fg_multiplier = 2;
        presets.push_back({L"DLSS-G 2x", L"NVIDIA DLSS-G 2x, no SR readback", p});
    }

    const float preset_gap = 12.0f;
    const float preset_w = (w - preset_gap * 3.0f) / 4.0f;
    for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
        const float cx = x + (preset_w + preset_gap) * i;
        const D2D1_RECT_F card = Rect(cx, 160, cx + preset_w, 258);
        widgets.Card(card);
        renderer_->FillCircle(cx + 16, 178, 4.0f, ToD2D(i == 3 ? theme.accent
                                                                : theme.text_faint));
        renderer_->Text(presets[i].name, Rect(cx + 28, 166, cx + preset_w - 14, 190),
                        12.5f, ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        renderer_->TextEllipsis(presets[i].detail,
                                Rect(cx + 14, 194, cx + preset_w - 14, 214), 9.5f,
                                ToD2D(theme.text_faint));
        if (widgets.Button(3110 + i, Rect(cx + 14, 220, cx + preset_w - 14, 252),
                           L"Apply preset", i == 3)) {
            settings_ = presets[i].settings;
            if (Apply()) {
                Toast(std::wstring(L"Preset applied: ") + presets[i].name);
            }
        }
    }

    widgets.Section(Rect(x, 278, x + w, 294), L"SAVED PROFILES");
    if (profiles_.empty()) {
        widgets.Card(Rect(x, 304, x + w, 392));
        renderer_->Text(L"No profiles yet.", Rect(x + 18, 320, x + w - 18, 344),
                        14.0f, ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        renderer_->Text(L"Create one from the current configuration, or import a "
                        L"profile JSON.",
                        Rect(x + 18, 346, x + w - 18, 368), 10.5f,
                        ToD2D(theme.text_faint));
        return;
    }

    float y = 304.0f;
    int index = 0;
    for (const auto& profile : profiles_) {
        if (index >= 6) {
            break;
        }
        widgets.Card(Rect(x, y, x + w, y + 70));
        renderer_->Text(Widen(profile.name).c_str(),
                        Rect(x + 18, y + 10, x + w - 470, y + 32), 13.5f,
                        ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        const std::wstring warning = ProfileWarning(profile);
        const std::wstring summary =
            Summary(profile) +
            (warning.empty() ? std::wstring() : L"  |  needs " + warning);
        renderer_->TextEllipsis(summary.c_str(),
                                Rect(x + 18, y + 36, x + w - 470, y + 58), 10.0f,
                                ToD2D(warning.empty() ? theme.text_dim : theme.warning));
        if (profile.is_default) {
            widgets.StatusPill(Rect(x + w - 458, y + 20, x + w - 384, y + 46),
                               L"DEFAULT", theme.accent, true);
        }
        const float bx = x + w - 372.0f;
        if (widgets.Button(3200 + index * 10, Rect(bx, y + 18, bx + 70, y + 52),
                           L"Apply", true)) {
            settings_ = profile.settings;
            if (Apply()) {
                Toast(warning.empty() ? std::wstring(L"Profile applied")
                                      : L"Applied; missing: " + warning,
                      !warning.empty());
            }
        }
        if (widgets.Button(3201 + index * 10, Rect(bx + 76, y + 18, bx + 146, y + 52),
                           L"Default", false)) {
            const Status status = host_->Profiles()->SetDefault(profile.id);
            if (status.ok()) {
                RefreshProfiles();
                Toast(L"Default profile set");
            } else {
                Toast(Widen(status.message()), true);
            }
        }
        if (widgets.Button(3202 + index * 10, Rect(bx + 152, y + 18, bx + 222, y + 52),
                           L"Export", false)) {
            std::wstring path = Widen(profile.id) + L".json";
            if (PickFile(window_->hwnd(), true, path,
                         L"Profile JSON\0*.json\0All files\0*.*\0")) {
                const Status status = host_->Profiles()->Export(profile.id, Narrow(path));
                Toast(status.ok() ? std::wstring(L"Profile exported")
                                  : Widen(status.message()),
                      !status.ok());
            }
        }
        if (widgets.Button(3203 + index * 10, Rect(bx + 228, y + 18, bx + 298, y + 52),
                           L"Delete", false)) {
            const Status status = host_->Profiles()->Delete(profile.id);
            if (status.ok()) {
                RefreshProfiles();
                Toast(L"Profile deleted");
            } else {
                Toast(Widen(status.message()), true);
            }
        }
        y += 78.0f;
        ++index;
    }
}
void NextApp::RenderDiagnostics(Widgets& widgets) {
    const ThemeTokens& theme = widgets.Tokens();
    const float x = ContentX();
    const float w = ContentWidth();
    PageHeader(widgets, L"WORKSPACE", L"Diagnostics", L"Live counters, system facts and report output");

    const float gap = 14.0f;
    const float card_w = (w - gap) * 0.5f;
    const float card_h = 136.0f;
    auto card = [&](int column, int row, const wchar_t* caption) {
        const float cx = x + (card_w + gap) * column;
        const float cy = 138.0f + (card_h + gap) * row;
        widgets.Card(Rect(cx, cy, cx + card_w, cy + card_h));
        widgets.Section(Rect(cx + 16, cy + 12, cx + card_w - 16, cy + 28), caption);
        return std::pair<float, float>(cx + 16, cy + 38);
    };
    {
        const auto [cx, cy] = card(0, 0, L"SYSTEM");
        renderer_->Text(Widen(system_.os).c_str(), Rect(cx, cy, cx + card_w - 32, cy + 22),
                        13.0f, ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        renderer_->TextEllipsis(Widen(system_.cpu).c_str(),
                                Rect(cx, cy + 26, cx + card_w - 32, cy + 46), 11.0f,
                                ToD2D(theme.text_dim));
        renderer_->Text((std::to_wstring(system_.logical_cores) + L" threads  |  " +
                         std::to_wstring(system_.ram_mb / 1024) + L" GB RAM").c_str(),
                        Rect(cx, cy + 50, cx + card_w - 32, cy + 72), 11.0f,
                        ToD2D(theme.text_faint));
    }
    {
        const auto [cx, cy] = card(1, 0, L"GPU / BACKENDS");
        renderer_->TextEllipsis(Widen(system_.gpu.name).c_str(),
                                Rect(cx, cy, cx + card_w - 32, cy + 22), 13.0f,
                                ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        renderer_->Text((std::to_wstring(system_.gpu.vram_mb / 1024) + L" GB VRAM  |  " +
                         (system_.gpu.driver.empty()
                              ? std::wstring(L"driver unknown")
                              : std::wstring(L"driver ") + Widen(system_.gpu.driver)))
                            .c_str(),
                        Rect(cx, cy + 26, cx + card_w - 32, cy + 46), 11.0f,
                        ToD2D(theme.text_dim));
        renderer_->Text((std::wstring(L"VRAM: ") +
                         std::to_wstring(system_.gpu.vram_mb / 1024) + L" GB" +
                         L"  |  DLSS: " +
                         (system_.dlss_sr ? L"available" : L"missing"))
                            .c_str(),
                        Rect(cx, cy + 50, cx + card_w - 32, cy + 72), 11.0f,
                        ToD2D(theme.text_faint));
    }
    {
        const auto [cx, cy] = card(0, 1, L"DISPLAY");
        if (!system_.displays.empty()) {
            const auto& display = system_.displays.front();
            renderer_->Text((std::to_wstring(display.width) + L"x" +
                             std::to_wstring(display.height) + L" @ " +
                             std::to_wstring(display.refresh_hz) + L" Hz")
                                .c_str(),
                            Rect(cx, cy, cx + card_w - 32, cy + 22), 13.0f,
                            ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        } else {
            renderer_->Text(L"No display detected", Rect(cx, cy, cx + card_w - 32, cy + 22),
                            13.0f, ToD2D(theme.text));
        }
        renderer_->Text((std::to_wstring(system_.displays.size()) + L" monitor(s)  |  " +
                         Widen(std::string(ToString(settings_.display.refresh))))
                            .c_str(),
                        Rect(cx, cy + 26, cx + card_w - 32, cy + 46), 11.0f,
                        ToD2D(theme.text_dim));
    }
    {
        const auto [cx, cy] = card(1, 1, L"FILES");
        const std::wstring settings_path = Widen(paths_.settings_file.string());
        const std::wstring log_path = Widen(paths_.log_file.string());
        renderer_->TextEllipsis(settings_path.c_str(),
                                Rect(cx, cy, cx + card_w - 32, cy + 20), 10.5f,
                                ToD2D(theme.text_dim));
        renderer_->TextEllipsis(log_path.c_str(),
                                Rect(cx, cy + 24, cx + card_w - 32, cy + 44), 10.5f,
                                ToD2D(theme.text_dim));
        renderer_->Text(L"Profiles and exports live in the same data folder.",
                        Rect(cx, cy + 50, cx + card_w - 32, cy + 72), 10.5f,
                        ToD2D(theme.text_faint));
    }

    float y = 138.0f + (card_h + gap) * 2.0f;
    widgets.Card(Rect(x, y, x + w, y + 196));
    widgets.Section(Rect(x + 16, y + 12, x + w - 16, y + 28), L"UI LOOP TIMING");
    const DiagnosticsSnapshot snapshot = host_->Diagnostics()->Snapshot();
    double uptime = 0.0;
    if (auto* collector = dynamic_cast<DiagnosticsCollector*>(host_->Diagnostics())) {
        uptime = collector->UptimeSeconds();
    }
    const float col = w / 4.0f;
    auto metric = [&](int index, const wchar_t* caption, const std::wstring& value) {
        const float cx = x + 16.0f + col * index;
        renderer_->Text(caption, Rect(cx, y + 42, cx + col - 24, y + 58), 10.0f,
                        ToD2D(theme.text_faint), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        renderer_->Text(value.c_str(), Rect(cx, y + 62, cx + col - 24, y + 92), 18.0f,
                        ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
    };
    wchar_t buffer[64] = {};
    std::swprintf(buffer, 64, L"%.2f ms", snapshot.frame_p50_ms);
    metric(0, L"P50", buffer);
    std::swprintf(buffer, 64, L"%.2f ms", snapshot.frame_p95_ms);
    metric(1, L"P95", buffer);
    std::swprintf(buffer, 64, L"%.2f ms", snapshot.frame_p99_ms);
    metric(2, L"P99", buffer);
    metric(3, L"UPTIME", std::to_wstring(static_cast<int>(uptime)) + L" s");
    const StreamSnapshot stream =
        streaming_ ? streaming_->Snapshot() : StreamSnapshot{};
    wchar_t stream_line[220] = {};
    if (stream.connected) {
        std::swprintf(stream_line, 220,
                      L"Stream: %dx%d @ %.1f fps  |  decode %.2f ms  |  cadence %.1f / %.1f ms  |  %.0f kbps",
                      stream.source_width, stream.source_height, stream.source_fps,
                      stream.decode_ms, cadence_p50_, cadence_p99_,
                      stream.bitrate_kbps);
    } else {
        std::swprintf(stream_line, 220,
                      L"No active session. UI loop and diagnostics are still live.");
    }
    renderer_->Text(stream_line, Rect(x + 16, y + 104, x + w - 16, y + 126), 10.5f,
                    ToD2D(stream.connected ? theme.text_dim : theme.text_faint));
    renderer_->Text((L"UI frames: " + std::to_wstring(ui_frames_) + L"  |  " +
                     std::to_wstring(static_cast<int>(uptime)) + L" s uptime")
                        .c_str(),
                    Rect(x + 16, y + 128, x + w - 16, y + 148), 10.5f,
                    ToD2D(theme.text_faint));

    wchar_t scanout[240] = {};
    if (stream.connected && watching_ && !fg_covering_) {
        unsigned best_v = 0;
        unsigned best_n = 0;
        for (unsigned i = 1; i < hold_counts_.size(); ++i) {
            if (hold_counts_[i] > best_n) {
                best_n = hold_counts_[i];
                best_v = i;
            }
        }
        const double best_pct =
            hold_total_ > 0 ? 100.0 * static_cast<double>(best_n) / hold_total_ : 0.0;
        std::swprintf(scanout, 240,
                      L"Scanout: %.1f Hz measured  |  refresh holds %llu/s  |  "
                      L"holds %uv %.0f%%  |  loop p99 %.2f ms  |  target %.1f Hz",
                      present_refresh_hz_, refresh_holds_rate_, best_v, best_pct,
                      loop_p99_, static_cast<double>(RefreshHz()));
    } else if (stream.connected && fg_covering_) {
        if (fg_fps_ > 0.5) {
            std::swprintf(scanout, 240,
                          L"Scanout: generator window  |  %.1f fps shown  |  source %.1f fps  |  "
                          L"target %.1f Hz",
                          fg_fps_, stream.source_fps, static_cast<double>(RefreshHz()));
        } else {
            std::swprintf(scanout, 240,
                          L"Scanout: generator window  |  DLSS-G %dx  |  source %.1f fps  |  "
                          L"target %.1f Hz",
                          EffectiveFgMultiplier(), stream.source_fps,
                          static_cast<double>(RefreshHz()));
        }
    } else if (stream.connected) {
        std::swprintf(scanout, 240,
                      L"Scanout: %.1f Hz desktop  |  not in Watch  |  target %.1f Hz",
                      present_refresh_hz_, static_cast<double>(RefreshHz()));
    } else {
        std::swprintf(scanout, 240,
                      L"Scanout: %.1f Hz desktop  |  loop p99 %.2f ms  |  target %.1f Hz",
                      present_refresh_hz_, loop_p99_, static_cast<double>(RefreshHz()));
    }
    renderer_->Text(scanout, Rect(x + 16, y + 152, x + w - 16, y + 176), 10.5f,
                    ToD2D(theme.text_faint));

    y += 212.0f;
    if (widgets.Button(3301, Rect(x, y, x + 190, y + 38), L"Write report")) {
        const auto report = paths_.settings_file.parent_path() / "diagnostics.txt";
        const Status status = host_->Diagnostics()->WriteReport(report.string());
        Toast(status.ok() ? std::wstring(L"Report written: ") + PathW(report)
                          : Widen(status.message()),
              !status.ok());
    }
    if (widgets.Button(3302, Rect(x + 200, y, x + 390, y + 38), L"Open data folder",
                       false)) {
        const std::wstring folder = paths_.settings_file.parent_path().wstring();
        ::ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (widgets.Button(3303, Rect(x + 400, y, x + 590, y + 38), L"Session report",
                       false)) {
        WriteSessionReport();
    }
    if (widgets.Button(3304, Rect(x + 600, y, x + 790, y + 38), L"Run benchmark",
                       false)) {
        StartBenchmark();
    }
}

void NextApp::RenderSettings(Widgets& widgets) {
    const ThemeTokens& theme = widgets.Tokens();
    const float x = ContentX();
    const float w = ContentWidth();
    PageHeader(widgets, L"APPLICATION", L"Settings", L"Central configuration, validated and saved on every change");

    static const wchar_t* categories[] = {
        L"General", L"Audio", L"Controller", L"Advanced"};
    const float list_w = 238.0f;
    float y = 138.0f;
    for (int i = 0; i < static_cast<int>(std::size(categories)); ++i) {
        const D2D1_RECT_F row = Rect(x, y, x + list_w, y + 38);
        if (widgets.NavItem(9400 + i, row, categories[i], settings_category_ == i, 14)) {
            settings_category_ = i;
        }
        y += 40.0f;
    }
    renderer_->Text(L"Streaming, AI, Display and Overlay",
                    Rect(x, y + 10, x + list_w, y + 28), 10.0f,
                    ToD2D(theme.text_faint));
    renderer_->Text(L"now keep their own pages. This page",
                    Rect(x, y + 28, x + list_w, y + 46), 10.0f,
                    ToD2D(theme.text_faint));
    renderer_->Text(L"holds only the extras.",
                    Rect(x, y + 46, x + list_w, y + 64), 10.0f,
                    ToD2D(theme.text_faint));

    const float px = x + list_w + 24.0f;
    const float pw = x + w - px;
    widgets.Card(Rect(px, 138, px + pw, logical_height_ - 40));
    SettingsControls controls(widgets, settings_, system_, true);
    controls.Reset();
    float cy = 156.0f;
    switch (settings_category_) {
        case 0: cy = controls.General(px + 18, cy, pw - 36); break;
        case 1: cy = controls.Audio(px + 18, cy, pw - 36); break;
        case 2: cy = controls.Controller(px + 18, cy, pw - 36); break;
        case 3: cy = controls.Advanced(px + 18, cy, pw - 36); break;
        default: break;
    }
    if (controls.Changed()) {
        Apply();
    }
    (void)cy;
}

void NextApp::RenderAboutPage(Widgets& widgets) {
    const ThemeTokens& theme = widgets.Tokens();
    const float x = ContentX();
    const float w = ContentWidth();
    const std::string app_version = AppVersion();
    const bool beta = app_version.find('-') != std::string::npos;
    const std::wstring about_version =
        L"Veyla " + Widen(app_version) +
        (beta ? L"  |  beta release" : L"  |  stable release");
    PageHeader(widgets, L"APPLICATION", L"About", about_version.c_str(),
               beta ? L"BETA" : L"STABLE", true);

    widgets.Card(Rect(x, 138, x + w, 238));
    renderer_->FillRounded(Rect(x + 18, 154, x + 66, 202), 12.0f,
                           ToD2D(theme.accent));
    renderer_->Text(L"B", Rect(x + 18, 154, x + 66, 202), 24.0f, ToD2D(theme.text),
                    DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    renderer_->Text(L"Veyla", Rect(x + 80, 152, x + w - 20, 182),
                    20.0f, ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
    renderer_->Text(L"Version 2.7.3  |  win64  |  C++20 / Win32 / Direct2D / D3D11",
                    Rect(x + 80, 182, x + w - 20, 204), 11.5f,
                    ToD2D(theme.text_dim));
    renderer_->Text(L"PS5 Remote Play with native DualSense input, DLSS Super Resolution, "
                    L"DLSS-G through the NVIDIA worker.",
                    Rect(x + 80, 204, x + w - 20, 226), 11.5f,
                    ToD2D(theme.text_faint));

    const float gap = 14.0f;
    const float col = (w - gap) * 0.5f;
    widgets.Card(Rect(x, 252, x + col, 484));
    widgets.Section(Rect(x + 18, 266, x + col - 18, 282), L"RUNTIMES");
    float ly = 294.0f;
    auto runtime = [&](const wchar_t* name, bool present, const wchar_t* detail) {
        renderer_->FillCircle(x + 26, ly + 8, 3.2f,
                              ToD2D(present ? theme.success : theme.warning));
        renderer_->Text(name, Rect(x + 38, ly, x + col - 16, ly + 18), 12.0f,
                        ToD2D(theme.text), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        renderer_->Text(present ? L"available" : L"missing",
                        Rect(x + col - 90, ly, x + col - 16, ly + 18), 10.0f,
                        ToD2D(present ? theme.success : theme.warning),
                        DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING);
        renderer_->Text(detail, Rect(x + 38, ly + 17, x + col - 16, ly + 34), 9.5f,
                        ToD2D(theme.text_faint));
        ly += 34.0f;
    };
    runtime(L"DLSS Super Resolution", system_.dlss_sr, L"nvngx_dlss.dll");
    runtime(L"DLSS Frame Generation", system_.dlss_fg,
            system_.dlss_fg_multi ? L"NVIDIA native MFG (up to 6x)"
                                  : L"NVIDIA runtime (2x)");
    runtime(L"Neural Rendering", system_.nr_worker, L"NGX + DLSS NR worker");

    const float rx = x + col + gap;
    widgets.Card(Rect(rx, 252, rx + col, 484));
    widgets.Section(Rect(rx + 18, 266, rx + col - 18, 282), L"SYSTEM");
    float ry = 294.0f;
    auto row = [&](const wchar_t* name, const std::wstring& value) {
        renderer_->Text(name, Rect(rx + 18, ry, rx + 110, ry + 18), 10.0f,
                        ToD2D(theme.text_faint), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        renderer_->TextEllipsis(value.c_str(), Rect(rx + 120, ry, rx + col - 18, ry + 18),
                                11.0f, ToD2D(theme.text));
        ry += 28.0f;
    };
    row(L"OS", Widen(system_.os));
    row(L"CPU", Widen(system_.cpu));
    row(L"GPU", system_.gpu.present ? Widen(system_.gpu.name) : L"not detected");
    row(L"VRAM", std::to_wstring(system_.gpu.vram_mb / 1024) + L" GB");
    row(L"RAM", std::to_wstring(system_.ram_mb / 1024) + L" GB");
    row(L"Display", system_.displays.empty()
                        ? L"not reported"
                        : std::to_wstring(system_.displays[0].width) + L"x" +
                              std::to_wstring(system_.displays[0].height) + L" @ " +
                              std::to_wstring(system_.displays[0].refresh_hz) + L" Hz");

    widgets.Card(Rect(x, 498, x + w, 690));
    widgets.Section(Rect(x + 18, 512, x + w - 18, 528), L"DATA & DIAGNOSTICS");
    float py = 538.0f;
    auto path = [&](const wchar_t* name, const std::filesystem::path& value) {
        renderer_->Text(name, Rect(x + 18, py, x + 130, py + 18), 10.0f,
                        ToD2D(theme.text_faint), DWRITE_FONT_WEIGHT_SEMI_BOLD);
        renderer_->TextEllipsis(value.wstring().c_str(),
                                Rect(x + 138, py, x + w - 18, py + 18), 10.5f,
                                ToD2D(theme.text_dim));
        py += 24.0f;
    };
    path(L"Settings", paths_.settings_file);
    path(L"Profiles", paths_.profiles_dir);
    path(L"Log", paths_.log_file);
    path(L"Executable", std::filesystem::path(system_.exe_dir));

    if (widgets.Button(9601, Rect(x + 18, py + 10, x + 206, py + 48),
                       L"Open data folder")) {
        const std::wstring folder = paths_.settings_file.parent_path().wstring();
        ::ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (widgets.Button(9602, Rect(x + 216, py + 10, x + 404, py + 48),
                       L"Export diagnostics", false)) {
        const auto report = paths_.settings_file.parent_path() / "diagnostics.txt";
        const Status status = host_->Diagnostics()->WriteReport(report.string());
        Toast(status.ok() ? std::wstring(L"Diagnostics: ") + PathW(report)
                          : Widen(status.message()),
              !status.ok());
    }
    if (widgets.Button(9603, Rect(x + 414, py + 10, x + 602, py + 48),
                       L"Session report", false)) {
        WriteSessionReport();
    }

    renderer_->Text(L"Components: chiaki-ng session core, FFmpeg, NVIDIA NGX/DLSS, "
                    L"NeuralScreen worker. No RTX VSR. "
                    L"Noto Sans is SIL OFL.",
                    Rect(x, 706, x + w, 726), 10.0f, ToD2D(theme.text_faint));
}
bool NextApp::Apply() {
    last_apply_error_.clear();
    // A generator only ever runs next to its own upscaler. Profiles and old
    // config files can still carry a mixed pair; drop the generator here so
    // every path into the engine follows the same rule. "auto" is resolved
    // against the adapter at present time and is checked there.
    if ((settings_.ai.SrIsFsr() && settings_.ai.fg_backend == AiBackend::DlssFg) ||
        (settings_.ai.SrIsDlss() && settings_.ai.fg_backend == AiBackend::FsrFg)) {
        settings_.ai.fg_backend = AiBackend::None;
        settings_.ai.frame_generation = false;
    }
    const AppSettings before = host_->Settings();
    const ApplyScope scope = ClassifySettingsChange(before, settings_);
    if (streaming_) {
        // Remote Play needs a floor of 3 decoded frames for a VFR console
        // clock; the user buffer setting is the floor, not just a hint.
        streaming_->SetBufferFloor(settings_.streaming.frame_buffer);
    }
    // The "previous" values must come from the settings the engine is actually
    // running with (host), not from `settings_`, which the caller has already
    // replaced with the new file. With settings_ on both sides every AI
    // comparison was false and live changes were ignored until a reconnect.
    const AiSettings previous_ai = before.ai;
    const int previous_fg_mult =
        EffectiveFgMultiplierFor(before, stream_unique_fps_, true);
    const Status status = host_->ApplySettings(settings_);
    if (!status.ok()) {
        last_apply_error_ = status.message();
        Toast(Widen(status.message()), true);
        settings_ = host_->Settings();
        overlay_status_ = L"Change rejected: " + Widen(status.message());
        overlay_status_error_ = true;
        return false;
    }
    settings_ = host_->Settings();
    last_apply_scope_ = scope;
    const int current_fg_mult = EffectiveFgMultiplier();
    if (settings_.ai.frame_generation &&
        settings_.ai.fg_backend == AiBackend::DlssFg) {
        const int cap = FgMultiplierCap();
        if (settings_.ai.fg_multiplier > cap) {
            LogPrintf(LogLevel::Info,
                      "[next] DLSS-G %dx capped to %dx: %d fps source on %d Hz",
                      settings_.ai.fg_multiplier, cap, settings_.streaming.fps,
                      RefreshHz());
        }
    }
    if (before.general.update_channel != settings_.general.update_channel &&
        settings_.general.check_updates) {
        const std::string repo = settings_.general.update_repo.empty()
                                     ? std::string("bulinatu/Veyla")
                                     : settings_.general.update_repo;
        update_.Check(repo, settings_.general.update_channel == 1, AppVersion());
    }
    if (streaming_) {
        streaming_->SetCpuPixels(NeedsCpuPixels() || (watching_ && !stream_dx12_));
    }
    if (before.video.reflex != settings_.video.reflex) {
        reflex_failed_ = false;
    }
    ApplyReflex();
    haptic_strength_.store(settings_.controller.rumble_strength);
    pad_rate_hz_.store(std::clamp(settings_.controller.poll_hz, 60, 1000));
    ApplyPresenterTarget();
    ApplyEnhance();
    const bool surface_change =
        before.video.vsync != settings_.video.vsync ||
        (before.streaming.frame_buffer == 0) !=
            (settings_.streaming.frame_buffer == 0) ||
        before.ai.frame_generation != settings_.ai.frame_generation;
    if (surface_change && watching_ && (stream_presenter_ || stream_dx12_)) {
        // ALLOW_TEARING and the surface type are creation flags. Recreate the
        // surface so a live vsync/AI change takes effect now. The SR context is
        // bound to the old device and must be dropped with it. Stop the native
        // generator while the DX12 surface still owns its shared-resource
        // cache, so ResetSharedCache can retire the last submission.
        StopDlssFgDx12();
        // The old device is about to disappear; do not keep a dangling NVAPI
        // device pointer for a later mode change.
        reflex_applied_ = -1;
        reflex_device_ = nullptr;
        stream_dx12_.reset();
        stream_presenter_.reset();
        dlss_ready_ = false;
        dlss_failed_ = false;
        dlss_process_failures_ = 0;
        if (dlss_sr_) {
            dlss_sr_->Shutdown();
        }
        EnsureStreamSurface();
        redraw_needed_ = true;
    }
    if (auto* logger = dynamic_cast<Logger*>(host_->Log())) {
        logger->SetLevel(settings_.advanced.log_level);
    }
    if (previous_ai.super_resolution != settings_.ai.super_resolution ||
        previous_ai.sr_output != settings_.ai.sr_output ||
        previous_ai.sr_quality != settings_.ai.sr_quality ||
        previous_ai.sr_preset != settings_.ai.sr_preset ||
        previous_ai.fsr_quality != settings_.ai.fsr_quality ||
        previous_ai.fsr_sharpness != settings_.ai.fsr_sharpness ||
        previous_ai.sr_model != settings_.ai.sr_model) {
        dlss_ready_ = false;
        dlss_failed_ = false;
        dlss_process_failures_ = 0;
        if (dlss_sr_) {
            dlss_sr_->Shutdown();
        }
        fsr_ready_ = false;
        fsr_failed_ = false;
        StopFsrFg();
        fsr_fg_failed_ = false;
        if (fsr_) {
            fsr_->Shutdown();
        }
        fsr_provider_.clear();
        if (stream_dx12_) {
            stream_dx12_->ResetSharedCache();
        }
    }
    if (previous_ai.frame_generation != settings_.ai.frame_generation ||
        previous_ai.fg_backend != settings_.ai.fg_backend ||
        previous_fg_mult != current_fg_mult) {
        StopDlssFg();
        dlss_fg_failed_ = false;
        StopDlssFgDx12();
        fg_dx12_failed_ = false;
        StopFsrFg();
        fsr_fg_failed_ = false;
        fsr_fg_reset_ = true;
    }
    const bool worker_ai_changed =
        AiWorkerRestartRequired(previous_ai, settings_.ai);
    // The multiplier is a live worker property. Apply it through the existing
    // per-frame IPC field instead of tearing down NGX and paying the worker
    // startup cost again. Other worker-owned settings still restart below.
    if (ai_worker_active_ && ai_worker_ && !worker_ai_changed &&
        previous_ai.fg_multiplier != settings_.ai.fg_multiplier &&
        settings_.ai.fg_multiplier > 0 && settings_.ai.frame_generation &&
        settings_.ai.fg_backend == AiBackend::DlssFg) {
        const int live_multiplier = std::clamp(
            EffectiveFgMultiplierFor(settings_, stream_unique_fps_, false), 2, 6);
        ai_worker_->SetFgMultiplier(live_multiplier);
        LogPrintf(LogLevel::Info,
                  "[next] live DLSS-G multiplier %dx applied without worker restart",
                  live_multiplier);
    }
    if (previous_ai.neural_render != settings_.ai.neural_render ||
        previous_ai.neural_style != settings_.ai.neural_style ||
        previous_ai.neural_intensity != settings_.ai.neural_intensity ||
        previous_ai.neural_tone != settings_.ai.neural_tone ||
        previous_ai.neural_structure != settings_.ai.neural_structure ||
        previous_ai.neural_skin != settings_.ai.neural_skin ||
        previous_ai.neural_passes != settings_.ai.neural_passes ||
        previous_ai.neural_scale != settings_.ai.neural_scale ||
        previous_ai.neural_unlock != settings_.ai.neural_unlock ||
        previous_ai.neural_ui != settings_.ai.neural_ui ||
        previous_ai.neural_mask != settings_.ai.neural_mask) {
        // The standalone worker is rebuilt on the next frame; the worker that
        // runs NR inside DLSS-G gets the new values live, so a slider move does
        // not restart frame generation. The decoder may switch between CPU
        // pixels and the GPU ring, so retire old wrappers first.
        StopNr();
        if (stream_dx12_) {
            stream_dx12_->ResetSharedCache();
        }
        nr_failed_ = false;
        if (dlss_fg_) {
            dlss_fg_->SetNeuralInWorker(NeuralInWorkerWanted());
            dlss_fg_->SetNeuralOptions(NeuralOptionsFrom(settings_.ai));
        }
    }
    if (ai_worker_active_ && worker_ai_changed) {
        // The worker owns its NGX features and receives the multiplier only in
        // Init. A live 2x <-> >2 change must restart it; doing this for every
        // AI setting also makes SR/FG/NR changes take effect immediately
        // instead of silently waiting for the next stream.
        RestartAiWorker();
    }
    if (scope == ApplyScope::StreamRestart && streaming_ && streaming_->Connected()) {
        stream_restart_pending_ = true;
    }
    overlay_status_ = ApplyScopeLabel(scope);
    overlay_status_error_ = false;
    last_overlay_update_ = -1.0;
    Toast(overlay_status_, scope == ApplyScope::ApplicationRestart);
    return true;
}

void NextApp::ApplySelectedProfile() {
    if (selected_profile_ < 0 ||
        selected_profile_ >= static_cast<int>(profiles_.size())) {
        overlay_status_ = L"No profile selected";
        overlay_status_error_ = true;
        return;
    }
    settings_ = profiles_[static_cast<std::size_t>(selected_profile_)].settings;
    if (Apply()) {
        overlay_status_ = L"Profile applied: " +
                          Widen(profiles_[static_cast<std::size_t>(selected_profile_)].name);
        overlay_status_error_ = false;
        last_overlay_update_ = -1.0;
    }
}

void NextApp::SetOverlayControl(bool open) {
    overlay_control_ = open;
    if (open) {
        overlay_.SetTab(0);
        overlay_status_ = L"Arrows / mouse change tabs and values";
        overlay_status_error_ = false;
    } else {
        overlay_.Hide();
    }
    last_overlay_update_ = -1.0;
}

void NextApp::BuildOverlayView() {
    const ThemeTokens& theme = ThemeFor(settings_.general.theme);
    OverlayView view;
    view.expanded = overlay_control_;
    view.live = streaming_ && streaming_->Connected();
    view.palette.background = RgbOf(theme.background);
    view.palette.panel = RgbOf(theme.surface);
    view.palette.panel_alt = RgbOf(theme.surface_alt);
    view.palette.border = RgbOf(theme.border);
    view.palette.text = RgbOf(theme.text);
    view.palette.text_dim = RgbOf(theme.text_dim);
    view.palette.text_faint = RgbOf(theme.text_faint);
    view.palette.accent = RgbOf(theme.accent);
    view.palette.accent_warm = RgbOf(theme.accent_warm);
    view.palette.success = RgbOf(theme.success);
    view.palette.warning = RgbOf(theme.warning);
    view.palette.error = RgbOf(theme.error);

    if (disconnect_armed_ && !overlay_control_) {
        OverlayView banner;
        banner.expanded = false;
        banner.live = true;
        banner.palette = view.palette;
        banner.compact_title = L"DISCONNECT ARMED";
        banner.subtitle = L"Press Esc again to disconnect";
        banner.status = L"F10 cancels";
        OverlayPage page;
        page.title = L"Disconnect";
        OverlayRow again;
        again.label = L"ESC AGAIN";
        again.value = L"DISCONNECT";
        again.enabled = false;
        OverlayRow cancel;
        cancel.label = L"F10";
        cancel.value = L"CANCEL";
        cancel.enabled = false;
        page.rows.push_back(std::move(again));
        page.rows.push_back(std::move(cancel));
        banner.pages.push_back(std::move(page));
        overlay_.Update(banner, settings_.overlay.opacity, settings_.overlay.position,
                        settings_.overlay.side, settings_.overlay.scale / 100.0f,
                        ActiveWindow()->hwnd());
        return;
    }

    const StreamSnapshot snapshot =
        streaming_ ? streaming_->Snapshot() : StreamSnapshot{};
    const DiagnosticsSnapshot diagnostics = host_->Diagnostics()->Snapshot();
    const int output_fps = OutputFpsNow();
    int out_w = snapshot.source_width;
    int out_h = snapshot.source_height;
    if (settings_.video.render_target != 0) {
        // The fixed target is the actual swapchain size on both surfaces.
        out_w = RenderTargetWidth(settings_.video.render_target);
        out_h = RenderTargetHeight(settings_.video.render_target);
    } else if (dlss_ready_ && dlss_sr_) {
        out_w = dlss_sr_->out_width();
        out_h = dlss_sr_->out_height();
    }

    const std::wstring profile_name =
        selected_profile_ >= 0 &&
                selected_profile_ < static_cast<int>(profiles_.size())
            ? Widen(profiles_[static_cast<std::size_t>(selected_profile_)].name)
            : L"Unsaved configuration";
    wchar_t subtitle[220] = {};
    std::swprintf(subtitle, 220,
                  L"%dx%d @ %.1f fps  ->  %dx%d @ %d fps requested  |  %s",
                  snapshot.source_width, snapshot.source_height, snapshot.source_fps,
                  out_w, out_h, output_fps, profile_name.c_str());
    view.subtitle = subtitle;
    view.title = L"Control center";
    view.status = overlay_status_.empty()
                      ? L"F10 / Esc close  |  arrows select  |  Enter apply"
                      : overlay_status_;
    view.status_error = overlay_status_error_;

    const bool sr_on = settings_.ai.super_resolution;
    const bool fg_on = settings_.ai.frame_generation;
    const bool dlss_fg = fg_on && settings_.ai.fg_backend == AiBackend::DlssFg;
    const bool dlaa = sr_on && (settings_.ai.sr_quality >= 5 ||
                                settings_.ai.sr_output == Resolution::R1080);

    auto info = [](const wchar_t* label, std::wstring value,
                   std::wstring detail = {}) {
        OverlayRow row;
        row.label = label;
        row.value = std::move(value);
        row.detail = std::move(detail);
        row.enabled = false;
        return row;
    };
    auto toggle = [](const wchar_t* label, bool value, OverlayAction action,
                     std::wstring detail = {}, bool enabled = true) {
        OverlayRow row;
        row.label = label;
        row.value = value ? L"On" : L"Off";
        row.detail = std::move(detail);
        row.enabled = enabled;
        row.toggle = true;
        row.toggle_value = value;
        row.action = action;
        return row;
    };
    auto stepper = [](const wchar_t* label, std::wstring value, OverlayAction previous,
                      OverlayAction next, std::wstring detail = {},
                      bool enabled = true) {
        OverlayRow row;
        row.label = label;
        row.value = std::move(value);
        row.detail = std::move(detail);
        row.enabled = enabled;
        row.stepper = true;
        row.previous = previous;
        row.next = next;
        return row;
    };
    auto action_row = [](const wchar_t* label, std::wstring value, OverlayAction action,
                         std::wstring detail = {}, bool enabled = true) {
        OverlayRow row;
        row.label = label;
        row.value = std::move(value);
        row.detail = std::move(detail);
        row.enabled = enabled;
        row.action = action;
        return row;
    };

    wchar_t buffer[220] = {};

    OverlayPage overview;
    overview.title = L"Info";
    {
        wchar_t fps_text[96] = {};
        if (content_fps_ > 10.0 && std::abs(content_fps_ - snapshot.source_fps) > 1.0) {
            std::swprintf(fps_text, 96, L"%.0f fps  (%.0f content)", snapshot.source_fps,
                          content_fps_);
        } else {
            std::swprintf(fps_text, 96, L"%.0f fps", snapshot.source_fps);
        }
        wchar_t latency[96] = {};
        std::swprintf(latency, 96, L"age %.1f ms  |  %.1f ms to screen", last_age_ms_,
                      ActivePresenter() ? ActivePresenter()->present_lag_ms() : 0.0);
        overview.rows.push_back(info(L"FRAME", fps_text, latency));
    }
    if (settings_.overlay.show_performance) {
        std::swprintf(buffer, 220, L"%.1f / %.1f ms", cadence_p50_, cadence_p99_);
        overview.rows.push_back(info(L"CADENCE", buffer, L"p50 / p99 output interval"));
    }
    std::swprintf(buffer, 220, L"%dx%d @ %.1f fps", snapshot.source_width,
                  snapshot.source_height, snapshot.source_fps);
    overview.rows.push_back(info(L"INPUT", buffer, L"decoded source"));
    std::swprintf(buffer, 220, L"%dx%d @ %d fps", out_w, out_h, output_fps);
    overview.rows.push_back(info(L"OUTPUT", buffer,
                                 settings_.video.render_target == 0
                                     ? L"native window / fullscreen"
                                     : L"fixed render target"));
    if (settings_.overlay.show_performance) {
        std::swprintf(buffer, 220, L"%.2f ms", snapshot.decode_ms);
        overview.rows.push_back(info(L"DECODE", buffer, L"network to RGBA"));
    }
    if (settings_.overlay.show_processing) {
        overview.rows.push_back(info(
            L"SUPER RESOLUTION",
            sr_on ? (dlaa ? L"DLAA" : Widen(std::string(ToString(settings_.ai.sr_output))))
                  : L"Off",
            sr_on ? (dlaa ? L"native AA at the stream size" : L"NGX upscale")
                  : L"presenter upscale only"));
        overview.rows.push_back(info(
            L"FRAME GENERATION",
            fg_on && dlss_fg
                ? std::wstring(L"DLSS-G ") +
                      std::to_wstring(EffectiveFgMultiplier()) + L"x"
                : L"Off",
            dlss_fg ? (fg_fps_ > 0.5
                           ? std::to_wstring(static_cast<int>(fg_fps_)) + L" shown fps"
                           : std::to_wstring(OutputFpsNow()) + L" fps requested")
                    : L"source cadence only"));
    }
    if (settings_.overlay.show_stream) {
        std::swprintf(buffer, 220, L"%.0f kbps  |  loss %.2f%%", snapshot.bitrate_kbps,
                      snapshot.loss_percent);
        overview.rows.push_back(info(L"STREAM", buffer, Widen(snapshot.console_name)));
    }
    if (settings_.overlay.show_gpu) {
        overview.rows.push_back(info(L"GPU", Widen(system_.gpu.name),
                                     std::to_wstring(system_.gpu.vram_mb / 1024) +
                                         L" GB VRAM"));
    }
    view.pages.push_back(std::move(overview));

    OverlayPage sr;
    sr.title = L"SR";
    sr.rows.push_back(toggle(L"Super resolution", sr_on, OverlayAction::ToggleSr,
                             L"DLSS Super Resolution (NGX)", system_.dlss_sr));
    sr.rows.push_back(stepper(L"Quality", QualityLabel(settings_.ai.sr_quality),
                              OverlayAction::SrQualityPrev,
                              OverlayAction::SrQualityNext,
                              L"DLAA stays at the stream size", sr_on));
    sr.rows.push_back(stepper(
        L"Output", settings_.ai.sr_quality >= 5
                       ? std::wstring(L"Native (DLAA)")
                       : Widen(std::string(ToString(settings_.ai.sr_output))),
        OverlayAction::SrOutputPrev, OverlayAction::SrOutputNext,
        L"1080p / 1440p / 2160p; 2160p cannot feed DLSS-G",
        sr_on && settings_.ai.sr_quality < 5));
    {
        static const int pct[6] = {33, 50, 58, 66, 77, 100};
        const int index = std::clamp(settings_.ai.sr_quality, 0, 5);
        wchar_t scale[64] = {};
        if (sr_on && settings_.ai.sr_quality < 5) {
            std::swprintf(scale, 64, L"%d%%  |  %dx%d -> %dx%d", pct[index],
                          (int)((settings_.ai.sr_output == Resolution::R2160 ? 3840 : 2560) *
                                pct[index] / 100),
                          (int)((settings_.ai.sr_output == Resolution::R2160 ? 2160 : 1440) *
                                pct[index] / 100),
                          settings_.ai.sr_output == Resolution::R2160 ? 3840 : 2560,
                          settings_.ai.sr_output == Resolution::R2160 ? 2160 : 1440);
        } else {
            std::swprintf(scale, 64, L"100%%  |  native AA");
        }
        sr.rows.push_back(info(L"RENDER SCALE", scale));
    }
    sr.rows.push_back(info(L"BACKEND", L"DLSS Super Resolution",
                           system_.dlss_sr ? L"nvngx_dlss.dll" : L"runtime missing"));
    sr.rows.push_back(info(L"ENGINE", dlss_ready_ ? L"Active" : L"Idle",
                           dlss_ready_ ? L"feature created" : L"starts on next frame"));
    sr.rows.push_back(info(L"EFFECT",
                           std::wstring(ResolutionLabel(settings_.ai.sr_output)),
                           dlaa ? L"native AA; lowest-latency DLSS-G path"
                                : L"upscale before frame generation"));
    view.pages.push_back(std::move(sr));

    OverlayPage fg;
    fg.title = L"FG";
    fg.rows.push_back(toggle(L"Frame generation", fg_on, OverlayAction::ToggleFg,
                             L"generator owns presentation", system_.dlss_fg));
    fg.rows.push_back(action_row(
        L"Backend", dlss_fg ? L"DLSS-G" : L"Off",
        OverlayAction::FgBackendNext,
        dlss_fg ? L"NVIDIA worker presenter" : L"select a generator",
        fg_on));
    fg.rows.push_back(stepper(
        L"Multiplier",
        std::to_wstring(EffectiveFgMultiplier()) + L"x",
        OverlayAction::FgMultPrev, OverlayAction::FgMultNext,
        L"2x is the clean cadence; the panel caps the rest", dlss_fg));
    fg.rows.push_back(info(L"OUTPUT", std::to_wstring(output_fps) + L" fps",
                           L"source rate x multiplier"));
    const bool worker_fg =
        ai_worker_active_ && ai_worker_ && ai_worker_->status().dlssg_active;
    const bool proxy_active =
        worker_fg ? ai_worker_->status().proxy_ready : brp::media::DlssgProxyReady();
    const int fg_effective =
        worker_fg ? ai_worker_->status().effective_multiplier : EffectiveFgMultiplier();
    fg.rows.push_back(info(
        L"RUNTIME",
        dlss_fg ? (fg_effective > 2
                       ? (proxy_active ? L"SM86 proxy" : L"NVIDIA MFG")
                       : L"NVIDIA official")
                : L"none",
        dlss_fg ? (fg_effective > 2
                       ? (proxy_active
                              ? L"runtime-confirmed SM75/SM86 kernels"
                              : L"driver runtime")
                       : L"2x, NVIDIA-signed runtime")
                : L""));
    fg.rows.push_back(info(L"DISPLAYED",
                           std::to_wstring(static_cast<int>(
                               dlss_fg ? (fg_fps_ > 0.5 ? fg_fps_
                                                       : static_cast<double>(OutputFpsNow()))
                                       : static_cast<double>(display_rate_))) +
                               L" fps",
                           L"measured, not requested"));
    fg.rows.push_back(info(L"NOTE", dlss_fg ? L"flat depth + estimated motion" : L"",
                           L"video has no engine motion vectors"));
    view.pages.push_back(std::move(fg));

    OverlayPage display;
    display.title = L"Video";
    display.rows.push_back(toggle(L"Borderless fullscreen",
                                  window_ && window_->fullscreen(),
                                  OverlayAction::ToggleFullscreen,
                                  L"F11 also toggles it"));
    display.rows.push_back(toggle(L"Overlay statistics", settings_.overlay.enabled,
                                  OverlayAction::ToggleStats,
                                  L"compact mode stays click-through"));
    display.rows.push_back(stepper(
        L"Opacity",
        std::to_wstring(static_cast<int>(settings_.overlay.opacity * 100.0f)) + L"%",
        OverlayAction::OpacityDown, OverlayAction::OpacityUp, L"5% steps"));
    display.rows.push_back(stepper(
        L"Scale", std::to_wstring(settings_.overlay.scale) + L"%",
        OverlayAction::ScaleDown, OverlayAction::ScaleUp, L"75-200%"));
    display.rows.push_back(stepper(
        L"Sharpening", std::to_wstring(settings_.video.sharpening) + L"%",
        OverlayAction::SharpnessPrev, OverlayAction::SharpnessNext, L"live"));
    display.rows.push_back(action_row(
        L"Overlay side", settings_.overlay.side == 0 ? L"Left" : L"Right",
        OverlayAction::SideNext, L"side-docked panel"));
    display.rows.push_back(action_row(
        L"Vertical", settings_.overlay.position == 0
                        ? L"Top"
                        : (settings_.overlay.position == 1 ? L"Middle" : L"Bottom"),
        OverlayAction::VerticalNext, L"overlay anchor"));
    display.rows.push_back(action_row(
        L"Theme", settings_.general.theme == Theme::Dark ? L"Dark" : L"Light",
        OverlayAction::ToggleTheme, L"applies to the whole application"));
    std::swprintf(buffer, 220, L"%d Hz",
                  system_.displays.empty() ? 0 : system_.displays[0].refresh_hz);
    display.rows.push_back(info(L"REFRESH", buffer, L"current monitor"));
    view.pages.push_back(std::move(display));

    OverlayPage performance;
    performance.title = L"Perf";
    std::swprintf(buffer, 220, L"%.1f fps", snapshot.source_fps);
    performance.rows.push_back(info(L"SOURCE", buffer,
                                    content_fps_ > 10.0
                                        ? std::to_wstring(static_cast<int>(content_fps_)) +
                                              L" fps unique content"
                                        : L""));
    {
        wchar_t age_text[96] = {};
        std::swprintf(age_text, 96, L"%.1f ms", last_age_ms_);
        performance.rows.push_back(info(L"FRAME AGE", age_text,
                                        L"packet to pull; 0 is the target"));
        wchar_t present_text[96] = {};
        std::swprintf(present_text, 96, L"%.1f ms",
                      ActivePresenter() ? ActivePresenter()->present_lag_ms() : 0.0);
        performance.rows.push_back(info(L"PRESENT", present_text,
                                        L"until the next scanout, below one refresh"));
    }
    performance.rows.push_back(info(
        L"DISPLAYED",
        std::to_wstring(static_cast<int>(
            dlss_fg ? (fg_fps_ > 0.5 ? fg_fps_
                                    : static_cast<double>(OutputFpsNow()))
                    : static_cast<double>(display_rate_))) +
            L" fps"));
    std::swprintf(buffer, 220, L"%.2f ms", snapshot.decode_ms);
    performance.rows.push_back(info(L"DECODE", buffer));
    if (!dlss_fg && watching_) {
        wchar_t scanout_detail[96] = {};
        std::swprintf(buffer, 220, L"%.1f Hz", present_refresh_hz_);
        // A held refresh is normal when the source is slower than the display.
        // Subtract that baseline so this reads zero when pacing is healthy.
        const double expected_holds =
            std::max(0.0, present_refresh_hz_ - static_cast<double>(display_rate_));
        const double real_underruns =
            static_cast<double>(refresh_holds_rate_) - expected_holds;
        std::swprintf(scanout_detail, 96, L"%llu excess refresh holds/s",
                      static_cast<unsigned long long>(std::max(0.0, real_underruns)));
        performance.rows.push_back(info(L"SCANOUT", buffer, scanout_detail));
    }
    std::swprintf(buffer, 220, L"%.1f / %.1f ms", cadence_p50_, cadence_p99_);
    performance.rows.push_back(info(L"CADENCE", buffer, L"p50 / p99"));
    performance.rows.push_back(info(L"GENERATED",
                                    dlss_fg ? std::to_wstring(fg_dropped_) + L" dropped"
                                            : L"—",
                                    dlss_fg ? L"worker queue" : L"frame generation off"));
    std::swprintf(buffer, 220, L"%.2f / %.2f ms", diagnostics.frame_p50_ms,
                  diagnostics.frame_p99_ms);
    performance.rows.push_back(info(L"UI FRAME", buffer, L"p50 / p99"));
    performance.rows.push_back(action_row(L"Statistics", L"Reset",
                                          OverlayAction::ResetFrameStats,
                                          L"source, generated and cadence counters"));
    view.pages.push_back(std::move(performance));

    OverlayPage stream;
    stream.title = L"Stream";
    stream.rows.push_back(stepper(
        L"Source fps", std::to_wstring(settings_.streaming.fps) + L" fps",
        OverlayAction::FpsPrev, OverlayAction::FpsNext,
        L"STREAM RESTART required"));
    stream.rows.push_back(stepper(
        L"Bitrate",
        std::to_wstring(settings_.streaming.bitrate_kbps / 1000) + L" Mbps",
        OverlayAction::BitratePrev, OverlayAction::BitrateNext,
        L"STREAM RESTART required"));
    stream.rows.push_back(stepper(
        L"Decoder", Widen(settings_.streaming.decoder), OverlayAction::DecoderPrev,
        OverlayAction::DecoderNext, L"STREAM RESTART required"));
    stream.rows.push_back(stepper(
        L"Frame buffer",
        settings_.streaming.frame_buffer == 0
            ? std::wstring(L"Off")
            : std::to_wstring(settings_.streaming.frame_buffer) + L" frame(s)",
        OverlayAction::FrameBufferPrev, OverlayAction::FrameBufferNext,
        settings_.streaming.fps <= 30 ? L"live; 1 = even 8-refresh cadence"
                                       : L"live; 1 = one spare frame"));
    stream.rows.push_back(info(L"TRANSPORT", L"Reconnect to apply",
                               L"fps, bitrate and decoder are session options"));
    view.pages.push_back(std::move(stream));

    OverlayPage audio_page;
    audio_page.title = L"Audio";
    audio_page.rows.push_back(stepper(
        L"Buffer", std::to_wstring(settings_.audio.buffer_ms) + L" ms",
        OverlayAction::AudioBufferPrev, OverlayAction::AudioBufferNext,
        L"NEXT SESSION"));
    audio_page.rows.push_back(info(L"OUTPUT", L"Windows default",
                                   L"volume follows the Windows mixer"));
    view.pages.push_back(std::move(audio_page));

    OverlayPage pad_page;
    pad_page.title = L"Pad";
    pad_page.rows.push_back(stepper(
        L"Rumble", std::to_wstring(settings_.controller.rumble_strength) + L" / 5",
        OverlayAction::RumblePrev, OverlayAction::RumbleNext, L"live"));
    pad_page.rows.push_back(stepper(
        L"Poll rate", std::to_wstring(settings_.controller.poll_hz) + L" Hz",
        OverlayAction::PadRatePrev, OverlayAction::PadRateNext,
        L"live; USB is the most consistent at 1000 Hz"));
    view.pages.push_back(std::move(pad_page));
    OverlayPage profile;
    profile.title = L"Profile";
    profile.rows.push_back(stepper(L"Profile", profile_name, OverlayAction::ProfilePrev,
                                   OverlayAction::ProfileNext,
                                   L"select, then apply", !profiles_.empty()));
    profile.rows.push_back(action_row(L"Apply profile", L"Apply",
                                      OverlayAction::ProfileApply,
                                      L"settings and pipeline update live",
                                      !profiles_.empty()));
    profile.rows.push_back(action_row(L"Save configuration", L"New profile",
                                      OverlayAction::SaveProfile,
                                      L"captures the effective settings"));
    profile.rows.push_back(action_row(L"Leave Watch", L"Back to app",
                                      OverlayAction::LeaveWatch,
                                      L"Alt+F4 also leaves without disconnecting"));
    profile.rows.push_back(action_row(L"Disconnect", L"Disconnect",
                                      OverlayAction::DisconnectNow,
                                      L"ends the console session"));
    profile.rows.push_back(info(L"AVAILABLE",
                                std::to_wstring(profiles_.size()) + L" profile(s)"));
    profile.rows.push_back(info(L"STREAM CHANGE",
                                stream_restart_pending_ ? L"Reconnect required"
                                                        : L"None",
                                L"transport changes never apply mid-session"));
    profile.rows.push_back(info(L"DEFAULT",
                                settings_.console.name.empty()
                                    ? L"Not set"
                                    : Widen(settings_.console.name)));
    view.pages.push_back(std::move(profile));

    const float opacity = overlay_control_ ? 1.0f : settings_.overlay.opacity;
    overlay_.Update(view, opacity, settings_.overlay.position,
                    settings_.overlay.side, settings_.overlay.scale / 100.0f,
                    ActiveWindow()->hwnd());
}
void NextApp::HandleOverlayAction(OverlayAction action) {
    const StreamSnapshot snapshot = streaming_ ? streaming_->Snapshot() : StreamSnapshot{};
    auto changed = [&]() {
        if (settings_.ai.sr_quality >= 5) {
            settings_.ai.sr_output = Resolution::Native;
        }
        Apply();
        last_overlay_update_ = -1.0;
    };

    switch (action) {
        case OverlayAction::Close:
            SetOverlayControl(false);
            return;
        case OverlayAction::ToggleControl:
            SetOverlayControl(!overlay_control_);
            return;
        case OverlayAction::ToggleSr:
            settings_.ai.super_resolution = !settings_.ai.super_resolution;
            changed();
            break;
        case OverlayAction::SrQualityPrev:
        case OverlayAction::SrQualityNext: {
            int q = std::clamp(settings_.ai.sr_quality, 0, 5);
            q += action == OverlayAction::SrQualityNext ? 1 : -1;
            if (q < 0) q = 5;
            if (q > 5) q = 0;
            settings_.ai.sr_quality = q;
            changed();
            break;
        }
        case OverlayAction::SrOutputPrev:
        case OverlayAction::SrOutputNext: {
            if (settings_.ai.sr_quality >= 5) {
                break;
            }
            int index = 1;
            if (settings_.ai.sr_output == Resolution::R1440) index = 2;
            if (settings_.ai.sr_output == Resolution::R2160) index = 3;
            index += action == OverlayAction::SrOutputNext ? 1 : -1;
            if (index < 1) index = 3;
            if (index > 3) index = 1;
            settings_.ai.sr_output = index == 1   ? Resolution::R1080
                                     : index == 2 ? Resolution::R1440
                                                  : Resolution::R2160;
            changed();
            break;
        }
        case OverlayAction::ToggleFg:
            settings_.ai.frame_generation = !settings_.ai.frame_generation;
            changed();
            break;
        case OverlayAction::FgBackendNext:
            // Cycle only inside the SR family that is selected. With FSR SR
            // the only choice today is off; DLSS-G stays blocked.
            if (settings_.ai.SrWantsFsr(system_.gpu.nvidia)) {
                settings_.ai.fg_backend = AiBackend::None;
            } else {
                settings_.ai.fg_backend =
                    settings_.ai.fg_backend == AiBackend::DlssFg
                        ? AiBackend::None
                        : AiBackend::DlssFg;
            }
            settings_.ai.frame_generation =
                settings_.ai.fg_backend == AiBackend::DlssFg;
            changed();
            break;
        case OverlayAction::FgMultPrev:
        case OverlayAction::FgMultNext:
            if (settings_.ai.fg_backend == AiBackend::DlssFg) {
                const int max_multiplier = FgMultiplierCap();
                int m = EffectiveFgMultiplier();
                m += action == OverlayAction::FgMultNext ? 1 : -1;
                settings_.ai.fg_multiplier =
                    std::clamp(m, 2, max_multiplier);
                changed();
            }
            break;
        case OverlayAction::ToggleStats:
            settings_.overlay.enabled = !settings_.overlay.enabled;
            changed();
            break;
        case OverlayAction::OpacityDown:
            settings_.overlay.opacity =
                std::max(0.10f, settings_.overlay.opacity - 0.05f);
            changed();
            break;
        case OverlayAction::OpacityUp:
            settings_.overlay.opacity =
                std::min(1.0f, settings_.overlay.opacity + 0.05f);
            changed();
            break;
        case OverlayAction::ScaleDown:
            settings_.overlay.scale = std::max(75, settings_.overlay.scale - 5);
            changed();
            break;
        case OverlayAction::ScaleUp:
            settings_.overlay.scale = std::min(200, settings_.overlay.scale + 5);
            changed();
            break;
        case OverlayAction::PositionNext:
            settings_.overlay.position = (settings_.overlay.position + 1) & 3;
            changed();
            break;
        case OverlayAction::ToggleFullscreen:
            ToggleBorderlessFullscreen();
            overlay_status_ = window_ && window_->fullscreen() ? L"Borderless fullscreen"
                                                               : L"Windowed";
            overlay_status_error_ = false;
            last_overlay_update_ = -1.0;
            break;
        case OverlayAction::ToggleTheme:
            settings_.general.theme = settings_.general.theme == Theme::Dark
                                          ? Theme::Light
                                          : Theme::Dark;
            changed();
            break;
        case OverlayAction::ProfilePrev:
        case OverlayAction::ProfileNext: {
            if (profiles_.empty()) {
                break;
            }
            const int count = static_cast<int>(profiles_.size());
            selected_profile_ += action == OverlayAction::ProfileNext ? 1 : -1;
            if (selected_profile_ < 0) selected_profile_ = count - 1;
            if (selected_profile_ >= count) selected_profile_ = 0;
            overlay_status_ = L"Profile: " +
                              Widen(profiles_[static_cast<std::size_t>(selected_profile_)].name);
            overlay_status_error_ = false;
            last_overlay_update_ = -1.0;
            break;
        }
        case OverlayAction::ProfileApply:
            ApplySelectedProfile();
            break;
        case OverlayAction::SaveProfile: {
            Profile created;
            const Status status = host_->Profiles()->Create(
                "Profile " + std::to_string(profiles_.size() + 1), settings_, created);
            if (status.ok()) {
                RefreshProfiles();
                overlay_status_ = L"Profile saved";
                overlay_status_error_ = false;
            } else {
                overlay_status_ = Widen(status.message());
                overlay_status_error_ = true;
            }
            last_overlay_update_ = -1.0;
            break;
        }
        case OverlayAction::ResetFrameStats:
            display_shown_.store(0);
            display_shown_last_ = 0;
            display_rate_ = 0;
            video_intervals_.Reset();
            cadence_p50_ = 0.0;
            cadence_p99_ = 0.0;
            overlay_status_ = L"Frame statistics reset";
            overlay_status_error_ = false;
            last_overlay_update_ = -1.0;
            break;
        case OverlayAction::FpsPrev:
        case OverlayAction::FpsNext:
            settings_.streaming.fps = settings_.streaming.fps == 30 ? 60 : 30;
            changed();
            break;
        case OverlayAction::BitratePrev:
            settings_.streaming.bitrate_kbps =
                std::clamp(settings_.streaming.bitrate_kbps - 10000, 5000, 200000);
            changed();
            break;
        case OverlayAction::BitrateNext:
            settings_.streaming.bitrate_kbps =
                std::clamp(settings_.streaming.bitrate_kbps + 10000, 5000, 200000);
            changed();
            break;
        case OverlayAction::DecoderPrev:
        case OverlayAction::DecoderNext: {
            static const char* kDecoders[] = {"auto", "d3d11va", "d3d12va",
                                              "vulkan", "cuda", "software"};
            int index = 0;
            for (int i = 0; i < 6; ++i) {
                if (settings_.streaming.decoder == kDecoders[i]) {
                    index = i;
                }
            }
            index = (index + (action == OverlayAction::DecoderNext ? 1 : 5)) % 6;
            settings_.streaming.decoder = kDecoders[index];
            changed();
            break;
        }
        case OverlayAction::FrameBufferPrev:
            settings_.streaming.frame_buffer =
                std::clamp(settings_.streaming.frame_buffer - 1, 0, 3);
            changed();
            break;
        case OverlayAction::FrameBufferNext:
            settings_.streaming.frame_buffer =
                std::clamp(settings_.streaming.frame_buffer + 1, 0, 3);
            changed();
            break;
        case OverlayAction::RumblePrev:
            settings_.controller.rumble_strength =
                std::clamp(settings_.controller.rumble_strength - 1, 0, 5);
            haptic_strength_.store(settings_.controller.rumble_strength);
            changed();
            break;
        case OverlayAction::RumbleNext:
            settings_.controller.rumble_strength =
                std::clamp(settings_.controller.rumble_strength + 1, 0, 5);
            haptic_strength_.store(settings_.controller.rumble_strength);
            changed();
            break;
        case OverlayAction::PadRatePrev:
        case OverlayAction::PadRateNext: {
            static const int kRates[4] = {125, 250, 500, 1000};
            int index = 0;
            for (int i = 0; i < 4; ++i) {
                if (settings_.controller.poll_hz >= kRates[i]) {
                    index = i;
                }
            }
            index = (index + (action == OverlayAction::PadRateNext ? 1 : 3)) % 4;
            settings_.controller.poll_hz = kRates[index];
            pad_rate_hz_.store(kRates[index]);
            changed();
            break;
        }
        case OverlayAction::AudioBufferPrev:
            settings_.audio.buffer_ms = std::clamp(settings_.audio.buffer_ms - 5, 5, 200);
            changed();
            break;
        case OverlayAction::AudioBufferNext:
            settings_.audio.buffer_ms = std::clamp(settings_.audio.buffer_ms + 5, 5, 200);
            changed();
            break;
        case OverlayAction::SharpnessPrev:
            settings_.video.sharpening = std::clamp(settings_.video.sharpening - 5, 0, 100);
            changed();
            break;
        case OverlayAction::SharpnessNext:
            settings_.video.sharpening = std::clamp(settings_.video.sharpening + 5, 0, 100);
            changed();
            break;
        case OverlayAction::SideNext:
            settings_.overlay.side = settings_.overlay.side == 0 ? 1 : 0;
            changed();
            break;
        case OverlayAction::VerticalNext:
            settings_.overlay.position = (std::clamp(settings_.overlay.position, 0, 2) + 1) % 3;
            changed();
            break;
        default:
            break;
    }
    (void)snapshot;
}
void NextApp::RefreshProfiles() {
    profiles_.clear();
    host_->Profiles()->List(profiles_);
    if (selected_profile_ >= static_cast<int>(profiles_.size())) {
        selected_profile_ = static_cast<int>(profiles_.size()) - 1;
    }
}

void NextApp::Toast(const std::wstring& text, bool error) {
    if (!settings_.general.notifications && !error) {
        return;
    }
    toast_text_ = text;
    toast_error_ = error;
    toast_until_ = now_ + 2.6;
}

void NextApp::Notify(std::string text, const char* kind, std::string action) {
    if (text.empty()) {
        return;
    }
    notice_kind_ = kind == nullptr ? "info" : kind;
    notice_text_ = std::move(text);
    notice_action_ = std::move(action);
    ++notice_seq_;
    notice_at_ = std::chrono::steady_clock::now();
    const bool error = notice_kind_ == "error";
    // The native shell and the Rust shell share one result. The bridge carries
    // the same text; Toast only paints it for the classic window.
    Toast(Widen(notice_text_), error);
    if (error) {
        LogWarning("[ui] " + notice_text_);
    } else {
        LogInfo("[ui] " + notice_text_);
    }
}

void NextApp::ProbeIfNeeded(double now) {
    // Enumerating adapters and monitors can take tens of milliseconds. Never do
    // it while a stream is presenting: a full system probe on the presentation
    // thread is a visible hitch, and the startup snapshot is already complete.
    if (watching_) {
        return;
    }
    if (last_probe_ < 0.0 || now - last_probe_ > 30.0) {
        system_ = ProbeSystem();
        last_probe_ = now;
    }
}

void NextApp::HandlePinInput() {
    brp::Win32Window* input_window = ActiveWindow();
    if (!input_window) {
        return;
    }
    const int key = input_window->ConsumeKey();
    const int character = input_window->ConsumeChar();
    if (overlay_control_) {
        if (key == VK_F10) {
            SetOverlayControl(false);
            return;
        }
        if (key == VK_ESCAPE) {
            SetOverlayControl(false);
            disconnect_armed_ = true;
            last_overlay_update_ = -1.0;
            return;
        }
        if (key != 0) {
            overlay_.Key(key);
        }
        return;
    }
    if (key == VK_F10 && watching_) {
        if (engine_mode_) {
            // The expanded control center lives in the GPUI shell. Tell it to
            // toggle and keep the GDI overlay for compact stats only.
            if (disconnect_armed_) {
                disconnect_armed_ = false;
            }
            // We own the foreground right now, so grant the GPUI shell the
            // right to take it for the control center window.
            ::AllowSetForegroundWindow(ASFW_ANY);
            bridge_.Publish("E overlay-toggle");
            return;
        }
        if (disconnect_armed_) {
            disconnect_armed_ = false;
        }
        SetOverlayControl(true);
        return;
    }
    if (key == VK_F11) {
        ToggleBorderlessFullscreen();
        return;
    }
    if (key == VK_ESCAPE) {
        if (pin_focus_) {
            pin_focus_ = false;
            return;
        }
        // Esc is a two-step, persistent action: the first press arms the
        // disconnect and shows a banner over the stream; the second press, at
        // any time later, disconnects. No 2.5 s timeout, so Alt-Tab and coming
        // back does not lose the second press.
        if (disconnect_armed_) {
            disconnect_armed_ = false;
            DisconnectStream();
            return;
        }
        if (watching_) {
            disconnect_armed_ = true;
            last_overlay_update_ = -1.0;
            return;
        }
        return;
    }
    if (!pin_focus_) {
        return;
    }
    if (key == VK_BACK && !pin_.empty()) {
        pin_.pop_back();
    }
    if (character >= '0' && character <= '9' && pin_.size() < 8) {
        pin_.push_back(static_cast<char>(character));
    }
}
std::wstring NextApp::ClipboardText() const {
    std::wstring text;
    if (!window_ || !::OpenClipboard(window_->hwnd())) {
        return text;
    }
    if (HANDLE data = ::GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* chars = static_cast<const wchar_t*>(::GlobalLock(data))) {
            text = chars;
            ::GlobalUnlock(data);
        }
    }
    ::CloseClipboard();
    return text;
}

std::wstring NextApp::W(const std::string& text) const { return Widen(text); }

std::wstring NextApp::ProfileWarning(const Profile& profile) const {
    const AiSettings& ai = profile.settings.ai;
    if (ai.super_resolution) {
        if (ai.SrWantsFsr(system_.gpu.nvidia)) {
            if (!system_.fsr_sr) {
                return L"FSR runtime missing";
            }
        } else if (!system_.dlss_sr) {
            return L"DLSS SR runtime missing";
        }
    }
    if (ai.frame_generation) {
        if (ai.fg_backend == AiBackend::DlssFg && !system_.dlss_fg) {
            return L"DLSS-G worker runtime missing";
        }
        if (ai.fg_backend == AiBackend::FsrFg && !system_.fsr_fg) {
            return L"FSR-G runtime missing";
        }
    }
    return {};
}
std::wstring NextApp::Summary(const Profile& profile) const {
    const auto& s = profile.settings;
    std::wstring summary =
        Widen(std::string(ToString(s.streaming.input))) + L" " +
        std::to_wstring(s.streaming.fps) + L" fps  ->  target " +
        RenderTargetLabel(s.video.render_target) + L" " +
        std::to_wstring(OutputFps(s, EffectiveFgMultiplierFor(s))) + L" fps";
    if (s.ai.frame_generation) {
        summary += L"  |  " + BackendLabel(s.ai.fg_backend);
    }
    if (s.ai.super_resolution) {
        const bool dlaa = s.ai.sr_quality >= 5 ||
                          s.ai.sr_output == Resolution::R1080;
        summary += dlaa ? L"  |  DLAA"
                        : L"  |  SR " + Widen(std::string(ToString(s.ai.sr_output)));
    }
    return summary;
}

bool NextApp::PullFrame(media::DecodedFrame& out) {
    if (!PullFrameRaw(out)) {
        return false;
    }
    // Age of the decoded picture since the decoder produced it. Packet arrival
    // and encoded-queue wait are measured separately (encwait); this is not an
    // end-to-end packet age.
    const double now_ms =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    const double age = now_ms - out.decoded_ms;
    if (age >= 0.0 && age < 2000.0) {
        probe_age_sum_ += age;
        probe_age_max_ = std::max(probe_age_max_, age);
        ++probe_age_n_;
        // Smoothed copy for the UI: a single frame's age is noisy because the
        // pull can land anywhere between two decode threads.
        last_age_ms_ = last_age_ms_ * 0.8 + age * 0.2;
        frame_age_.Add(age);
    }
    // Unique content rate: a 30 fps game streamed at 60 fps repeats every other
    // frame. Counting non-duplicates gives the real cadence for the UI and for
    // the AI stages.
    if (!out.duplicate) {
        if (out.decoded_ms > 0.0) {
            const double pulled_interval = brp::session::SourceIntervalMs(
                last_fg_unique_decoded_ms_, out.decoded_ms);
            if (pulled_interval > 0.0) {
                last_fg_unique_interval_ms_ = pulled_interval;
            }
            const double decoded_interval =
                streaming_ ? streaming_->UniqueIntervalMs() : 0.0;
            const double cadence =
                decoded_interval > 0.0 ? decoded_interval : pulled_interval;
            if (cadence > 0.0 && brp::diag::FrameDiagEnabled()) {
                source_interval_diag_.Add(cadence);
            }
            last_fg_unique_decoded_ms_ = out.decoded_ms;
        }
        if (content_window_ < 0.0) {
            content_window_ = now_;
        }
        ++content_unique_;
    }
    if (content_window_ >= 0.0 && now_ - content_window_ >= 1.0) {
        content_fps_ = content_unique_ / std::max(0.001, now_ - content_window_);
        content_unique_ = 0;
        content_window_ = now_;
    }
    return true;
}

bool NextApp::PullFrameRaw(media::DecodedFrame& out) {
    const int frame_buffer = std::clamp(settings_.streaming.frame_buffer, 0, 3);
    session::QueuePressureSample pressure;
    bool taken = false;
    if (frame_buffer <= 0) {
        // Lowest latency without skipping: every decoded frame is delivered in
        // order. Only a backlog past two frames is trimmed, so even a decode
        // burst cannot leave more than ~one frame of age in the queue.
        taken = streaming_->TakeFrameOrdered(out, 1, &pressure);
    } else {
        // Phase-locked pull: one source frame per source interval, on the display's
        // own tick grid. The decoded queue is primed and keeps one spare, so a
        // frame that arrives a few milliseconds late is covered instead of
        // shifting the whole cadence.
        // A console in a 30 fps quality mode ignores the 60 fps hint. Follow the
        // stream's measured rate, but keep the nominal 30/60 grid and express the
        // console clock deviation as a small trim (±2 %). A hard 60 quantisation
        // left a 60.7 fps console drifting 0.7 frames a second into the buffer.
        double measured_fps = static_cast<double>(settings_.streaming.fps);
        if (stream_source_fps_ > 10.0) {
            measured_fps = stream_source_fps_;
        }
        measured_fps = std::clamp(measured_fps, 24.0, 240.0);
        const double nominal_fps = QuantizeSourceFps(measured_fps);
        const double instant_drift =
            std::clamp(measured_fps / nominal_fps - 1.0, -0.02, 0.02);
        if (!clock_drift_init_) {
            clock_drift_smoothed_ = instant_drift;
            clock_drift_init_ = true;
        } else {
            // A 16 s time constant: follow the console's long-term clock, not a
            // one-second dip (58.8 fps) that would otherwise lower the output rate
            // and read as frames "decreasing".
            clock_drift_smoothed_ +=
                0.001 * (instant_drift - clock_drift_smoothed_);
        }
        clock_drift_smoothed_ =
            std::clamp(clock_drift_smoothed_, -0.02, 0.02);
        // Phase advances with real elapsed time, not with the number of loop
        // iterations: the loop runs at ~244 Hz on a 240 Hz panel, so counting calls
        // ran every frame about 2 % fast and drained the queue.
        const double source_fps =
            nominal_fps * (1.0 + clock_drift_smoothed_ + playout_trim_);
        const double pacer_fps = brp::session::PacerBurstFps(
            source_fps,
            streaming_ ? streaming_->UniqueIntervalMs() : 0.0);
        const double elapsed =
            playout_clock_ < 0.0 ? 0.0 : std::clamp(now_ - playout_clock_, 0.0, 0.1);
        playout_clock_ = now_;
        if (!brp::session::PacerFrameDue(video_phase_, elapsed, pacer_fps)) {
            return false;
        }
        taken = streaming_->TakeFrame(out, frame_buffer, false, &pressure);
    }
    if (!taken) {
        return false;
    }
    const double pull_qpc_ms = brp::diag::QpcMs(brp::diag::QpcNow());
    last_pull_gap_ms_ = last_pull_qpc_ms_ > 0.0 ? pull_qpc_ms - last_pull_qpc_ms_ : 0.0;
    last_pull_qpc_ms_ = pull_qpc_ms;
    if (pressure.seq != 0) {
        pressure.configured_buffer = frame_buffer;
        RecordQueuePressure(pressure);
    }
    // Once per frame: the queue error moves the consumer rate toward the
    // producer's real rate. Keep the correction gentle (+-0.5 %): a deeper
    // queue means the producer is slightly ahead, a shallower one means it is
    // behind, and the clock should nudge rather than hunt.
    playout_depth_ = streaming_->QueueDepth();
    // Setpoint one frame above the pop target: with a single spare the queue
    // ran empty about a quarter of the time, and each empty slot is a repeat.
    // BufferTarget is the burst ceiling, not the steady-state setpoint.
    // Demanding 3 frames on a matched 60 fps producer/consumer left the PI
    // thinking the queue was permanently starved and saturated the trim at
    // -2 %, which then dropped frames. One spare is the healthy depth.
    const double target = 1.0;
    const double error = static_cast<double>(playout_depth_) - target;
    const double abs_error = std::abs(error);
    const double trim_error = abs_error <= 1.0 ? 0.0 : error;
    const std::uint64_t unique_drops = streaming_->UniqueDrops();
    if (unique_drops != last_unique_drops_) {
        last_unique_drops_ = unique_drops;
        drop_boost_until_ = now_ + 2.0;
    }
    double limit = now_ < drop_boost_until_ ? 0.02 : 0.005;
    if (abs_error <= 1.0) {
        playout_error_since_ = -1.0;
    } else {
        if (playout_error_since_ < 0.0) {
            playout_error_since_ = now_;
        }
        if (now_ - playout_error_since_ > 1.0) {
            limit = 0.02;
        }
    }
    playout_integral_ = std::clamp(
        playout_integral_ + 0.0001 * trim_error, -limit, limit);
    // Inside ±1 frame of target, do not chase the error: a one-frame dip or
    // burst is absorbed by the emergency spare. Only persistent drift trims.
    if (abs_error <= 1.0) {
        playout_integral_ *= 0.995;
    }
    playout_trim_ = std::clamp(
        0.001 * trim_error + playout_integral_, -limit, limit);
    return true;
}

void NextApp::PresentVideo() {
    if (!streaming_) {
        return;
    }
    if (stream_dx12_) {
        PresentVideoDx12();
        return;
    }
    present_frame_ = false;
    brp::Presenter* video = ActivePresenter();

    const bool fg_mode = settings_.ai.frame_generation &&
                         settings_.ai.fg_backend == AiBackend::DlssFg &&
                         !settings_.ai.SrWantsFsr(system_.gpu.nvidia) &&
                         !dlss_fg_failed_;
    if (fg_mode) {
        const float background[4] = {0.01f, 0.008f, 0.016f, 1.0f};

        // If the worker is already attached but not covering (lost focus, the
        // NVIDIA overlay stole the foreground, Alt-Tab), keep the stream window
        // alive from the parent presenter. Skipping this froze on the last
        // presented image while audio continued.
        if (dlss_fg_ && dlss_fg_->ready() && dlss_fg_->attached()) {
            if (!overlay_pause_fg_) {
            dlss_fg_->FrameWindow(ActiveWindow()->hwnd(), now_);
        }
            fg_covering_ = dlss_fg_->covering();
            if (!fg_covering_) {
                media::DecodedFrame fallback;
                if (streaming_->TakeNewestFrame(fallback)) {
                    video_frame_ = std::move(fallback);
                    have_frame_ = true;
                    RecordVideoShown();
                }
                if (have_frame_ && !video_frame_.rgba.empty()) {
                    video->SetSourceFrame(video_frame_.rgba.data(), video_frame_.width,
                                          video_frame_.height, video_frame_.pq);
                    video->SetSourceFinal(false);
                    video->Render(now_);
                    present_frame_ = true;
                } else {
                    video->Clear(background);
                    present_frame_ = true;
                }
                return;
            }
        }

        bool new_frame = false;
        // The generator uses the same primed, phase-locked pull as the parent
        // path, plus a dedicated submit slot so its input cadence is exact.
        media::DecodedFrame frame;
        if (PullFrame(frame)) {
            video_frame_ = std::move(frame);
            have_frame_ = true;
            new_frame = true;
            EnhanceNeural(video_frame_);
        }

        auto publish = [&](std::vector<std::uint8_t>&& rgba, int width, int height,
                           std::shared_ptr<brp::media::CpuFramePool> pool = {}) {
            if (!EnsureDlssFg(width, height)) {
                if (pool && !rgba.empty()) {
                    pool->Give(std::move(rgba));
                }
                return false;
            }
            // The worker creates its presenter on the first Process(); submit
            // before looking for the window or the first frame never arrives
            // and the window never becomes visible.
            if (overlay_pause_fg_) {
                // The control center is open: keep the worker quiet so it
                // cannot raise itself over the panel or steal the foreground.
                if (pool && !rgba.empty()) {
                    pool->Give(std::move(rgba));
                }
                return true;
            }
            dlss_fg_->Submit(std::move(rgba), width, height, std::move(pool));
            dlss_fg_->FrameWindow(ActiveWindow()->hwnd(), now_);
            RecordVideoShown();
            return true;
        };

        auto show_standing = [&]() {
            if (have_frame_ && !video_frame_.rgba.empty()) {
                video->SetSourceFrame(video_frame_.rgba.data(), video_frame_.width,
                                           video_frame_.height, video_frame_.pq);
                video->SetSourceFinal(false);
                video->Render(now_);
            } else if (have_frame_ && video_frame_.gpu_view) {
                // GPU-only frame: the picture is already an RGBA texture on the
                // presenter's device.
                video->SetSourceView(static_cast<ID3D11ShaderResourceView*>(video_frame_.gpu_view),
                                          video_frame_.width, video_frame_.height,
                                          video_frame_.pq);
                video->SetSourceFinal(false);
                video->Render(now_);
            } else {
                video->Clear(background);
            }
            present_frame_ = true;
        };

        if (new_frame && have_frame_ && !video_frame_.rgba.empty() &&
            !video_frame_.duplicate) {
            int feed_w = video_frame_.width;
            int feed_h = video_frame_.height;
            std::vector<std::uint8_t> rgba;
            bool have_rgba = false;
            const bool sr_can_feed_fg =
                settings_.ai.sr_output != Resolution::R2160 ||
                settings_.ai.sr_quality >= 5;
            const auto fg_sr_started = std::chrono::steady_clock::now();
            if (settings_.ai.super_resolution && sr_can_feed_fg &&
                !settings_.ai.SrWantsFsr(system_.gpu.nvidia)) {
                if (EnsureDlssSr(feed_w, feed_h)) {
                    brp::media::NvDlssSr::Frame sr_frame;
                    std::string detail;
                    const int sw = feed_w;
                    const int sh = feed_h;
                    const int iw = dlss_sr_->in_width();
                    const int ih = dlss_sr_->in_height();
                    const std::uint8_t* input = video_frame_.rgba.data();
                    if (iw != sw || ih != sh) {
                        sr_scaled_.resize(static_cast<std::size_t>(iw) * ih * 4);
                        brp::media::DownscaleRgba(video_frame_.rgba.data(), sw, sh,
                                                  sr_scaled_.data(), iw, ih,
                                                  sr_scale_temp_);
                        input = sr_scaled_.data();
                    }
                    const bool sr_ok = dlss_sr_->Process(input, iw, ih, sr_frame, detail);
                    if (sr_ok && dlss_sr_->Readback(rgba, detail)) {
                        feed_w = dlss_sr_->out_width();
                        feed_h = dlss_sr_->out_height();
                        have_rgba = true;
                    } else {
                        dlss_failed_ = true;
                        LogPrintf(LogLevel::Warning, "[next] DLSS SR frame %dx%d: %s", iw,
                                  ih, detail.c_str());
                        Toast(L"DLSS SR readback: " + Widen(detail), true);
                    }
                }
            }
            bool fed = false;
            if (have_rgba) {
                fed = publish(std::move(rgba), feed_w, feed_h);
            }
            if (!fed) {
                // No SR, or the worker cannot take the SR size: the stream
                // frame itself is the generator input.
                publish(std::move(video_frame_.rgba), video_frame_.width,
                        video_frame_.height, video_frame_.cpu_pool);
            }
            sr_cpu_ms_ = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - fg_sr_started)
                             .count();
        }

        if (!dlss_fg_ || !dlss_fg_->ready()) {
            if (new_frame) {
                RecordVideoShown();
            }
            show_standing();
            return;
        }

        if (!overlay_pause_fg_) {
            dlss_fg_->FrameWindow(ActiveWindow()->hwnd(), now_);
        }
        fg_covering_ = dlss_fg_->covering();
        fg_fps_ = dlss_fg_->displayed_fps();
        fg_actual_mult_ = dlss_fg_->actual_multiplier();
        fg_dropped_ = dlss_fg_->dropped();
        if (dlss_fg_->failed()) {
            const std::wstring note = dlss_fg_->note();
            StopDlssFg();
            dlss_fg_failed_ = true;
            fg_covering_ = false;
            Toast(note.empty() ? L"DLSS-G stopped" : note, true);
            show_standing();
            return;
        }
        if (!dlss_fg_->attached()) {
            // The worker is running but its presenter window is not up yet.
            show_standing();
            return;
        }
        if (!fg_covering_) {
            // The worker is attached but hidden (lost focus, Alt-Tab, another
            // full-screen overlay). Keep presenting the stream window from the
            // parent; otherwise the picture freezes on the last presented
            // frame while audio continues.
            show_standing();
            return;
        }
        // The worker's topmost window is the picture. Do not present the
        // parent swapchain while it covers the screen: that makes DWM compose
        // a second full-size surface every vblank and adds a frame of latency
        // for no visible gain.
        return;
    }

    bool new_frame = false;
    media::DecodedFrame frame;
    if (PullFrame(frame)) {
        video_frame_ = std::move(frame);
        have_frame_ = true;
        new_frame = true;
        EnhanceNeural(video_frame_);
    }
    // A repeated 30 fps frame or an idle decoder is not new content: leave the
    // last presented image on screen instead of pushing an untouched backbuffer
    // through the flip chain.
    if (!new_frame && !redraw_needed_) {
        return;
    }
    redraw_needed_ = false;
    if (!have_frame_ || (video_frame_.rgba.empty() && !video_frame_.gpu_view)) {
        const float background[4] = {0.015f, 0.017f, 0.022f, 1.0f};
        video->Clear(background);
        present_frame_ = true;
        return;
    }

    const int width = video_frame_.width;
    const int height = video_frame_.height;
    if (new_frame && !video_frame_.duplicate) {
        bool sr_drawn = false;
        const auto sr_started = std::chrono::steady_clock::now();
        if (video_frame_.gpu_view && video_frame_.rgba.empty()) {
            // No AI stage needs system memory: present the video-processor
            // output in place, with no readback and no swscale.
            video->SetSourceView(static_cast<ID3D11ShaderResourceView*>(video_frame_.gpu_view),
                                      width, height, false);
            video->SetSourceFinal(false);
            sr_drawn = true;
        } else if (!settings_.ai.SrWantsFsr(system_.gpu.nvidia) &&
                   EnsureDlssSr(width, height)) {
            brp::media::NvDlssSr::Frame sr_frame;
            std::string detail;
            const int iw = dlss_sr_->in_width();
            const int ih = dlss_sr_->in_height();
            const std::uint8_t* input = video_frame_.rgba.data();
            if (iw != width || ih != height) {
                sr_scaled_.resize(static_cast<std::size_t>(iw) * ih * 4);
                brp::media::DownscaleRgba(video_frame_.rgba.data(), width, height,
                                          sr_scaled_.data(), iw, ih,
                                          sr_scale_temp_);
                input = sr_scaled_.data();
            }
            const bool sync_sr =
                settings_.streaming.frame_buffer > 0 && settings_.streaming.fps <= 30;
            if (dlss_sr_->Process(input, iw, ih, sr_frame, detail, sync_sr)) {
                video->SetSourceView(sr_frame.srv.Get(), dlss_sr_->out_width(),
                                          dlss_sr_->out_height(), video_frame_.pq);
                video->SetSourceFinal(false);
                sr_drawn = true;
            } else {
                dlss_failed_ = true;
                Toast(L"DLSS SR: " + Widen(detail), true);
            }
        }
        if (!sr_drawn) {
            video->SetSourceFrame(video_frame_.rgba.data(), width, height,
                                       video_frame_.pq);
            video->SetSourceFinal(false);
        }
        sr_cpu_ms_ = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - sr_started)
                         .count();
        RecordVideoShown();
    }
    // Redraw the standing frame only when a present is actually due: a new
    // unique frame, or a resize that left the backbuffer blank. Skipping the
    // idle presents keeps the flip queue from holding a frame nobody asked for.
    video->Render(now_);
    present_frame_ = true;
}

bool NextApp::PresentVideoDx12() {
    if (!streaming_ || !stream_dx12_) {
        return false;
    }
    // Retire decoder texture leases whose DX12 read has completed. This is
    // non-blocking; the decoder keeps its CPU fallback if both slots are busy.
    stream_dx12_->PollResourceRetirement();
    present_frame_ = false;
    if (ai_worker_active_) {
        PollAiWorker();
        if (ai_worker_active_ && !fg_pending_.empty()) {
            // One-pair lookahead: the worker can process the next source frame
            // while the current pair is on screen. It is bounded by the worker
            // output ring and never queues a second pair here.
            if (AiWorkerPrefetchRequested() && !ai_worker_fsr_ &&
                !ai_worker_pending_ && !ai_worker_have_output_) {
                PrefetchAiWorker();
            }
            return false;
        }
        if (ai_worker_active_ && ai_worker_pending_ && !ai_worker_have_output_) {
            return false;
        }
    }
    if (fsr_fg_dx12_ && settings_.ai.frame_generation) {
        // Separate AMD queue: same ring rule as DLSS-G, but it never touches
        // the NGX object or its output sets.
        const int next_set = fsr_fg_dx12_->next_output_set();
        for (const auto& pending : fg_pending_) {
            if (pending.set == next_set) {
                return false;
            }
        }
        if (!fg_pending_.empty()) {
            return false;
        }
    } else if (dlss_fg_dx12_ && settings_.ai.frame_generation) {
        // Do not write the set that a queued frame still points at. The ring
        // has three sets; a count-only cap could wrap onto the oldest pair
        // while its frames were still waiting, which read as a teleport.
        const int next_set = dlss_fg_dx12_->next_output_set();
        for (const auto& pending : fg_pending_) {
            if (pending.set == next_set) {
                ++fg_gate_blocks_;
                return false;
            }
        }
        if (!fg_pending_.empty()) {
            // One pair in flight is the minimum-latency order: generated then
            // real occupy the two slots, and the next input is pulled only
            // after the pair has been presented.
            ++fg_gate_blocks_;
            return false;
        }
    }
    // Asynchronous NR: the worker thread owns the blocking network call. This
    // thread only polls; if the deadline expires the held raw frame continues
    // and the late result is discarded by its source id. A deadline must never
    // drop the frame: it is the only copy of this picture in the pipeline.
    bool have_pipeline_frame = ai_worker_have_output_;
    if (!ai_worker_active_ && nr_awaiting_) {
        const double elapsed_ms = (now_ - nr_async_started_) * 1000.0;
        media::DecodedFrame result;
        const bool have_result = nr_async_ && nr_async_->TryTake(result);
        if (have_result && result.id == nr_frame_id_ &&
            result.width == video_frame_.width && result.height == video_frame_.height &&
            !result.rgba.empty() && result.rgba.size() == video_frame_.rgba.size()) {
            auto old_pool = std::move(video_frame_.cpu_pool);
            video_frame_.rgba.swap(result.rgba);
            // The result object now owns the raw pooled vector; its destructor
            // returns it to the pool exactly once.
            result.cpu_pool = std::move(old_pool);
            nr_awaiting_ = false;
            nr_last_ms_ = elapsed_ms;
            stage_.nr_ms = elapsed_ms;
            nr_ms_ = elapsed_ms;
            have_pipeline_frame = true;
            if (brp::diag::FrameDiagEnabled()) {
                nr_process_.Add(elapsed_ms);
            }
        } else if (now_ >= nr_deadline_at_) {
            if (have_result) {
                ++nr_stale_results_;
            }
            nr_awaiting_ = false;
            nr_last_ms_ = elapsed_ms;
            stage_.nr_ms = elapsed_ms;
            nr_ms_ = elapsed_ms;
            ++nr_late_skips_;
            have_pipeline_frame = true;
            if (brp::diag::FrameDiagEnabled()) {
                nr_process_.Add(elapsed_ms);
            }
        } else {
            if (have_result) {
                ++nr_stale_results_;
            }
            return false;
        }
    }

    if (!have_pipeline_frame) {
        media::DecodedFrame frame;
        if (PullFrame(frame)) {
            // Reuse the previous presentation buffer in the NR worker before
            // the frame (and its pool token) is replaced.
            if (nr_async_ && video_frame_.cpu_pool == nullptr &&
                !video_frame_.rgba.empty()) {
                nr_async_->Recycle(std::move(video_frame_.rgba));
            }
            video_frame_ = std::move(frame);
            have_frame_ = true;
            stage_ = FrameStage{};
            stage_.id = video_frame_.id;
            stage_.source_ms = video_frame_.source_ms;
            stage_.decoded_ms = video_frame_.decoded_ms;
            stage_.pull_ms = SecondsNow();
            if (ai_worker_active_) {
                if (!video_frame_.duplicate && !video_frame_.pq) {
                    SubmitAiWorker(video_frame_);
                    return false;
                }
                have_pipeline_frame = true;
            } else if (nr_async_ && nr_async_->ready() && settings_.ai.neural_render &&
                !nr_failed_ && !video_frame_.pq && !video_frame_.duplicate &&
                !video_frame_.rgba.empty() &&
                EnsureNr(video_frame_.width, video_frame_.height)) {
                if (nr_async_->failed()) {
                    nr_failed_ = true;
                    StopNr();
                } else if (nr_async_->Submit(video_frame_)) {
                    nr_awaiting_ = true;
                    nr_frame_id_ = video_frame_.id;
                    nr_async_started_ = now_;
                    nr_deadline_at_ = now_ + NrAsyncDeadlineSec();
                    return false;
                }
            }
            if (!ai_worker_active_) {
                EnhanceNeural(video_frame_);
            }
            have_pipeline_frame = true;
        }
    }

    const bool new_frame = have_pipeline_frame;
    const long long prep_start =
        brp::diag::FrameDiagEnabled() ? brp::diag::QpcNow() : 0;
    if (!new_frame && !redraw_needed_) {
        return false;
    }
    if (!have_frame_ || (video_frame_.rgba.empty() && !video_frame_.gpu_shared)) {
        return false;
    }
    if (video_frame_.width != source_frame_w_ ||
        video_frame_.height != source_frame_h_) {
        // A decoder resolution change creates a new ring and can reuse numeric
        // NT handle values. Retire all old wrappers/fences before this frame.
        stream_dx12_->ResetSharedCache();
        source_frame_w_ = video_frame_.width;
        source_frame_h_ = video_frame_.height;
    }
    // A repeated console frame is not new picture: leaving the last present on
    // screen is both cheaper and more stable than re-uploading it.
    if (video_frame_.duplicate && !redraw_needed_) {
        return false;
    }
    redraw_needed_ = false;

    const int width = video_frame_.width;
    const int height = video_frame_.height;
    // One upscaler family per frame. Frame generation is checked against the
    // same answer, so DLSS-G can never run on FSR SR (or the reverse).
    const bool want_fsr = settings_.ai.SrWantsFsr(system_.gpu.nvidia);
    const bool want_dlss = !want_fsr;
    bool drawn = false;
    HANDLE sr_handle = nullptr;
    int sr_width = width;
    int sr_height = height;
    auto run_sr = [&]() -> bool {
        if (!settings_.ai.super_resolution || video_frame_.rgba.empty()) {
            return false;
        }
        if (want_fsr) {
            if (!EnsureFsr(width, height)) {
                return false;
            }
            std::string detail;
            const int fiw = fsr_->in_width();
            const int fih = fsr_->in_height();
            const std::uint8_t* input = video_frame_.rgba.data();
            if (fiw != width || fih != height) {
                sr_scaled_.resize(static_cast<std::size_t>(fiw) * fih * 4);
                brp::media::DownscaleRgba(video_frame_.rgba.data(), width, height,
                                          sr_scaled_.data(), fiw, fih, sr_scale_temp_);
                input = sr_scaled_.data();
            }
            fsr_->SetSharpness(static_cast<float>(settings_.ai.fsr_sharpness) / 100.0f);
            if (!fsr_->Process(input, fiw, fih,
                               static_cast<float>(1000.0 / std::max(1, settings_.streaming.fps)),
                               detail)) {
                Toast(L"FSR: " + Widen(detail), true);
                return false;
            }
            sr_handle = fsr_->SharedHandle();
            sr_width = fsr_->out_width();
            sr_height = fsr_->out_height();
            return sr_handle != nullptr;
        }
        if (!EnsureDlssSr(width, height)) {
            return false;
        }
        brp::media::NvDlssSr::Frame sr_frame;
        std::string detail;
        const int iw = dlss_sr_->in_width();
        const int ih = dlss_sr_->in_height();
        const std::uint8_t* input = video_frame_.rgba.data();
        if (iw != width || ih != height) {
            sr_scaled_.resize(static_cast<std::size_t>(iw) * ih * 4);
            brp::media::DownscaleRgba(video_frame_.rgba.data(), width, height,
                                      sr_scaled_.data(), iw, ih, sr_scale_temp_);
            input = sr_scaled_.data();
        }
        if (!dlss_sr_->Process(input, iw, ih, sr_frame, detail)) {
            // One bad frame should not disable the upscaler for the rest of
            // the session. Retry on the next frame; after three consecutive
            // failures the feature is considered broken.
            if (++dlss_process_failures_ >= 3) {
                dlss_failed_ = true;
                LogPrintf(LogLevel::Warning, "[next] DLSS SR disabled: %s",
                          detail.empty() ? "process failed" : detail.c_str());
                Toast(L"DLSS SR: " + Widen(detail), true);
            }
            return false;
        }
        dlss_process_failures_ = 0;
        sr_handle = dlss_sr_->SharedHandle();
        sr_width = dlss_sr_->out_width();
        sr_height = dlss_sr_->out_height();
        return sr_handle != nullptr;
    };

    // Shared output clock for both generators. The frames only have to expose
    // `shared` and `set`; DLSS-G and FSR-G never share a context, only the
    // pacer that presents their shared handles.
    auto queue_fg_frames = [&](const auto& frames, int slots, bool interpolate,
                               bool worker_pair = false) -> bool {
        if (frames.empty()) {
            return false;
        }
        const int generated = static_cast<int>(frames.size()) - 1;
        slots = std::max(2, slots);
        const double measured =
            stream_unique_fps_ > 10.0
                ? stream_unique_fps_
                : (stream_source_fps_ > 10.0
                       ? stream_source_fps_
                       : (content_fps_ > 10.0
                              ? content_fps_
                              : static_cast<double>(settings_.streaming.fps)));
        const double nominal = QuantizeSourceFps(measured);
        const double instant_drift =
            std::clamp(measured / nominal - 1.0, -0.02, 0.02);
        if (!clock_drift_unique_init_) {
            clock_drift_unique_smoothed_ = instant_drift;
            clock_drift_unique_init_ = true;
        } else {
            clock_drift_unique_smoothed_ +=
                0.001 * (instant_drift - clock_drift_unique_smoothed_);
        }
        const double drift =
            std::clamp(clock_drift_unique_smoothed_, -0.02, 0.02);
        const double content = nominal * (1.0 + drift + playout_trim_);
        const double source_interval =
            streaming_ ? streaming_->UniqueIntervalMs() : last_fg_unique_interval_ms_;
        const double pair_fps = fg_burst_rate_.Update(source_interval, content);
        const double interval =
            1.0 / std::clamp(pair_fps, 24.0, 120.0);
        last_fg_interval_ms_ = interval * 1000.0;
        last_fg_content_fps_ = 1.0 / interval;
        const double step = interval / static_cast<double>(slots);
        const double enqueue_now = SecondsNow();
        output_due_ = brp::session::FgOutputBase(output_due_, enqueue_now);
        const double base = output_due_;
        const std::uint64_t pair = ++fg_pair_seq_;
        if (stage_.ready_ms <= 0.0) {
            stage_.ready_ms = enqueue_now;
        }
        stage_.slots = slots;
        auto make_pending = [&](HANDLE handle, bool generated_frame, double due,
                                int set) {
            FgPending pending;
            pending.shared = handle;
            pending.generated = generated_frame;
            pending.due = due;
            pending.set = set;
            pending.pair = pair;
            pending.queued_at = enqueue_now;
            pending.frame_id = stage_.id;
            pending.decoded_ms = stage_.decoded_ms;
            pending.source_ms = stage_.source_ms;
            pending.ready_ms = stage_.ready_ms;
            pending.nr_ms = stage_.nr_ms;
            pending.sr_ms = stage_.sr_ms;
            pending.fg_ms = stage_.fg_ms;
            pending.interval_ms = interval * 1000.0;
            pending.slots = slots;
            pending.worker_pair = worker_pair;
            return pending;
        };
        double at = base;
        for (int i = 1; i <= generated; ++i) {
            const HANDLE handle =
                interpolate ? frames[static_cast<std::size_t>(i)].shared
                            : frames[0].shared;
            fg_pending_.push_back(
                make_pending(handle, true, at,
                             frames[static_cast<std::size_t>(i)].set));
            at += step;
        }
        fg_pending_.push_back(
            make_pending(frames[0].shared, false, at, frames[0].set));
        output_due_ = base + interval;
        ++fg_pairs_submitted_;
        fg_queued_new_ = true;
        return true;
    };

    const bool want_fsr_fg =
        settings_.ai.frame_generation && settings_.ai.fg_backend == AiBackend::FsrFg &&
        want_fsr && !fsr_fg_failed_;
    const bool want_fg_dx12 =
        settings_.ai.frame_generation && settings_.ai.fg_backend == AiBackend::DlssFg &&
        want_dlss && !fg_dx12_failed_;
    if (ai_worker_active_ && ai_worker_have_output_) {
        const brp::media::AiWorkerClient::Output output = ai_worker_output_;
        ai_worker_have_output_ = false;
        stage_.nr_ms = output.nr_ms;
        stage_.sr_ms = output.sr_ms;
        stage_.fg_ms = output.fg_ms;
        if (ai_worker_output_ready_s_ > 0.0) {
            stage_.ready_ms = ai_worker_output_ready_s_;
        }
        if (output.kind == static_cast<std::int32_t>(brp::media::aiipc::PairKind::SuperResolution)) {
            if (stream_dx12_->DrawShared(output.handles[0], ai_worker_output_w_,
                                         ai_worker_output_h_, video_frame_.pq)) {
                if (ai_worker_ &&
                    worker_outputs_.Release(output.set, output.kind)) {
                    ai_worker_->Consume(output.set, output.kind);
                }
                drawn = true;
            } else if (ai_worker_ &&
                       worker_outputs_.Release(output.set, output.kind)) {
                // The SR output set must not stay leased after a failed draw.
                ai_worker_->Consume(output.set, output.kind);
            }
        } else {
            struct WorkerFrame {
                HANDLE shared;
                bool generated;
                int set;
            };
            std::vector<WorkerFrame> frames;
            frames.reserve(static_cast<std::size_t>(output.handle_count));
            frames.push_back({output.handles[0], false, output.set});
            for (int i = 1; i < output.handle_count; ++i) {
                frames.push_back({output.handles[i], true, output.set});
            }
            if (queue_fg_frames(frames, output.generated + 1, true, true)) {
                drawn = true;
                // Start the next worker input in this same tick instead of
                // waiting for the next loop iteration.
                if (!ai_worker_fsr_ && !ai_worker_pending_ &&
                    !ai_worker_have_output_) {
                    PrefetchAiWorker();
                }
            } else if (ai_worker_ &&
                       worker_outputs_.Release(output.set, output.kind)) {
                // Queueing failed before the pair owned a presentation slot.
                ai_worker_->Consume(output.set, output.kind);
            }
        }
    } else if (want_fsr_fg && !video_frame_.duplicate) {
        const bool sr_ok = run_sr();
        const int fg_width = sr_ok ? sr_width : width;
        const int fg_height = sr_ok ? sr_height : height;
        if (sr_ok && EnsureFsrFg(fg_width, fg_height)) {
            std::string detail;
            // FSR-G needs a motion field. Estimate the screen-wide vector from
            // the decoded frame; the NVIDIA OFA path is deliberately untouched.
            float motion_x = 0.0f;
            float motion_y = 0.0f;
            UpdateGlobalMotion(width, height, fg_width, fg_height, false, &motion_x,
                               &motion_y);
            // FSR expects the vector from current to previous (the probe with
            // a leftward pan interpolated with +dx, while the SAD estimator
            // returns current-minus-previous).
            fsr_fg_dx12_->SetGlobalMotion(-motion_x, -motion_y);
            fsr_fg_dx12_->SetFrameTime(
                static_cast<float>(1000.0 /
                                   std::max(24.0, stream_unique_fps_ > 10.0
                                                      ? stream_unique_fps_
                                                      : static_cast<double>(
                                                            settings_.streaming.fps))));
            const auto process_start = std::chrono::steady_clock::now();
            if (brp::diag::FrameDiagEnabled() && prep_start != 0) {
                prep_last_ms_ = brp::diag::QpcDeltaMs(prep_start, brp::diag::QpcNow());
                prep_.Add(prep_last_ms_);
            }
            const bool processed = fsr_fg_dx12_->ProcessShared(
                sr_handle, fg_width, fg_height, fsr_fg_reset_, detail);
            const auto process_end = std::chrono::steady_clock::now();
            fg_process_ms_sum_ +=
                std::chrono::duration<double, std::milli>(process_end - process_start)
                    .count();
            if (fg_timing_samples_ == 0) {
                fg_timing_start_ = now_;
            }
            if (++fg_timing_samples_ >= 60) {
                const double span = std::max(0.001, now_ - fg_timing_start_);
                const double content = std::max(24.0, stream_unique_fps_);
                const double step = 1.0 / content / 2.0;
                LogPrintf(LogLevel::Info,
                          "fsrfg: sr %.1f ms, process %.1f ms, %.1f fps, shown %.1f "
                          "fps, generated %d, cadence %.1f/%.1f, step %.2f ms real+%.2f ms, "
                          "rates src %.1f uni %.1f out %.1f",
                          fsr_ ? fsr_->last_ms() : 0.0,
                          fg_process_ms_sum_ / fg_timing_samples_,
                          fg_timing_samples_ / span,
                          static_cast<double>(display_rate_),
                          fsr_fg_dx12_->actual_generated(), cadence_p50_, cadence_p99_,
                          step * 1000.0, step * 1000.0, stream_source_fps_,
                          stream_unique_fps_, content * 2.0);
                fg_process_ms_sum_ = 0.0;
                fg_timing_start_ = now_;
                fg_timing_samples_ = 0;
            }
            if (processed) {
                fsr_fg_reset_ = false;
                const auto& frames = fsr_fg_dx12_->Frames();
                if (queue_fg_frames(frames, 2,
                                    fsr_fg_dx12_->interpolation_enabled())) {
                    drawn = true;
                }
            } else {
                fsr_fg_failed_ = true;
                StopFsrFg();
                Toast(L"FSR-G: " + Widen(detail), true);
            }
        }
    } else if (want_fg_dx12 && !video_frame_.duplicate) {
        const double sr_started_at = SecondsNow();
        const bool sr_ok = run_sr();
        stage_.sr_ms = (SecondsNow() - sr_started_at) * 1000.0;
        const int fg_width = sr_width;
        const int fg_height = sr_height;
        // DLSS-G is defined as a companion to DLSS SR. Running it on the raw
        // 1080p frame (when SR failed its first transient init) produced
        // 1080p generated frames instead of the selected 1440p output.
        if (sr_ok && EnsureDlssFgDx12(fg_width, fg_height)) {
            // Video has no engine motion vectors. Measure only how far the
            // frame moved: a slow pan can be interpolated by DLSS-G's own
            // optical flow, a fast one cannot and repeats the real frame.
            const auto motion_start = std::chrono::steady_clock::now();
            // DLSS-G's own optical-flow accelerator handles camera pans and
            // independently moving objects far better than one screen-wide
            // vector. Feed an empty field and let the runtime estimate the
            // motion; the global estimate stays as a development fallback.
            if (std::getenv("VEYLA_FG_GLOBAL") != nullptr) {
                UpdateGlobalMotion(width, height, fg_width, fg_height, true);
            } else {
                // Native path: OFA estimates the field. The CPU global-motion
                // estimator is only a development fallback; running it every
                // frame cost ~0.5 ms before the pair was even submitted.
                dlss_fg_dx12_->SetGlobalMotion(0.0f, 0.0f, true);
            }
            const auto process_start = std::chrono::steady_clock::now();
            if (brp::diag::FrameDiagEnabled() && prep_start != 0) {
                prep_last_ms_ = brp::diag::QpcDeltaMs(prep_start, brp::diag::QpcNow());
                prep_.Add(prep_last_ms_);
            }
            std::string detail;
            const bool processed = dlss_fg_dx12_->ProcessShared(
                sr_handle, fg_width, fg_height, fg_dx12_reset_, detail);
            const auto process_end = std::chrono::steady_clock::now();
            const double process_ms =
                std::chrono::duration<double, std::milli>(process_end - process_start)
                    .count();
            stage_.fg_ms = process_ms;
            if (brp::diag::FrameDiagEnabled()) {
                fg_process_diag_.Add(process_ms);
            }
            fg_motion_ms_sum_ +=
                std::chrono::duration<double, std::milli>(process_start - motion_start)
                    .count();
            fg_process_ms_sum_ += process_ms;
            if (fg_timing_samples_ == 0) {
                fg_timing_start_ = now_;
            }
            if (++fg_timing_samples_ >= 60) {
                const double span = std::max(0.001, now_ - fg_timing_start_);
                const double log_content =
                    stream_unique_fps_ > 10.0
                        ? stream_unique_fps_
                        : (stream_source_fps_ > 10.0 ? stream_source_fps_
                                                      : settings_.streaming.fps);
                const int log_slots =
                    std::max(2, dlss_fg_dx12_->effective_multiplier());
                const double pair_interval_ms =
                    last_fg_interval_ms_ > 0.0
                        ? last_fg_interval_ms_
                        : 1000.0 / std::max(24.0, log_content);
                const double log_step_ms =
                    brp::session::FgStepMs(pair_interval_ms, log_slots);
                LogPrintf(LogLevel::Info,
                          "dlssg: sr %.1f ms, process %.1f ms, motion %.1f ms, %.1f fps, "
                          "shown %.1f fps, generated %d, interp %d, shift %.1f/%.1f px, "
                          "bad %d/%d, due %d late %d, cadence %.1f/%.1f, "
                          "scanout %.1f Hz, step %.2f ms real+%.2f ms, "
                          "rates src %.1f uni %.1f out %.1f drift %.2f%% trim %.2f%%",
                          dlss_sr_ ? dlss_sr_->last_ms() : 0.0,
                          fg_process_ms_sum_ / fg_timing_samples_,
                          fg_motion_ms_sum_ / fg_timing_samples_,
                          fg_timing_samples_ / span,
                          static_cast<double>(display_rate_),
                          dlss_fg_dx12_->actual_generated(),
                          dlss_fg_dx12_->interpolation_enabled() ? 1 : 0,
                          motion_samples_ > 0 ? motion_shift_sum_ / motion_samples_ : 0.0,
                          motion_shift_max_, motion_bad_, motion_samples_,
                          fg_due_presented_, fg_due_late_,
                          cadence_p50_, cadence_p99_, present_refresh_hz_,
                          log_step_ms,
                          log_step_ms * static_cast<double>(log_slots - 1),
                          stream_source_fps_, stream_unique_fps_,
                          last_fg_content_fps_ > 0.0
                              ? last_fg_content_fps_ *
                                    dlss_fg_dx12_->effective_multiplier()
                              : 0.0,
                          clock_drift_unique_smoothed_ * 100.0,
                          playout_trim_ * 100.0);
                fg_process_ms_sum_ = 0.0;
                fg_motion_ms_sum_ = 0.0;
                fg_timing_start_ = now_;
                fg_timing_samples_ = 0;
                motion_shift_sum_ = 0.0;
                motion_shift_max_ = 0.0;
                motion_bad_ = 0;
                motion_samples_ = 0;
                fg_due_presented_ = 0;
                fg_due_late_ = 0;
                present_intervals_.Reset();
            }
            if (processed) {
                fg_dx12_reset_ = false;
                const auto& frames = dlss_fg_dx12_->Frames();
                if (queue_fg_frames(frames,
                                    dlss_fg_dx12_->effective_multiplier(),
                                    dlss_fg_dx12_->interpolation_enabled())) {
                    drawn = true;
                    fg_queue_max_ =
                        std::max(fg_queue_max_, static_cast<int>(fg_pending_.size()));
                }
            } else {
                Toast(L"DLSS-G: " + Widen(detail), true);
            }
        }
    }
    if (!drawn && !video_frame_.duplicate && !ai_worker_active_) {
        if (!sr_handle) {
            run_sr();
        }
        if (sr_handle) {
            drawn = stream_dx12_->DrawShared(sr_handle, sr_width, sr_height,
                                             video_frame_.pq);
        }
    }
    if (!drawn) {
        if (video_frame_.gpu_shared && video_frame_.rgba.empty()) {
            drawn = stream_dx12_->DrawShared(
                static_cast<HANDLE>(video_frame_.gpu_shared), width, height,
                video_frame_.pq, static_cast<HANDLE>(video_frame_.gpu_fence),
                video_frame_.gpu_fence_value, video_frame_.gpu_lease);
        } else if (!video_frame_.rgba.empty()) {
            drawn = stream_dx12_->DrawCpu(video_frame_.rgba.data(), width, height,
                                          video_frame_.pq);
        }
    }
    if (!drawn) {
        if (!stream_dx12_->status().empty()) {
            static double last_note = -1.0;
            if (now_ - last_note > 5.0) {
                last_note = now_;
                Toast(Widen(stream_dx12_->status()), true);
            }
        }
        return false;
    }
    if (fg_queued_new_) {
        // A real + generated pair was queued; TickDlssFgDx12 presents it on
        // the output clock instead of presenting the backbuffer now.
        fg_queued_new_ = false;
        return true;
    }
    present_frame_ = true;
    RecordVideoShown();
    return true;
}

bool NextApp::TickDlssFgDx12() {
    if (!stream_dx12_ || fg_pending_.empty()) {
        return false;
    }
    if (fg_pending_.front().due > now_ + 0.0005) {
        return false;
    }
    // A late worker pair can schedule several generated frames in the past.
    // Presenting them back-to-back reads as a stutter; real frames still keep
    // their slot. Drop only stale generated images, never the real frame.
    while (!fg_pending_.empty()) {
        const FgPending& front = fg_pending_.front();
        if (front.due > now_ + 0.0005 || !front.generated) {
            break;
        }
        const double late_ms = (now_ - front.due) * 1000.0;
        const double step_ms =
            front.interval_ms / std::max(1, front.slots);
        if (late_ms <= std::max(5.0, 1.5 * step_ms)) {
            break;
        }
        fg_pending_.pop_front();
        ++fg_generated_drops_;
        ++fg_generated_late_skips_;
    }
    if (fg_pending_.empty()) {
        return false;
    }
    const FgPending frame = fg_pending_.front();
    fg_pending_.pop_front();
    auto release_dropped_worker_set = [&]() {
        if (frame.worker_pair && !frame.generated && ai_worker_) {
            const std::int32_t kind = static_cast<std::int32_t>(
                brp::media::aiipc::PairKind::FrameGeneration);
            if (worker_outputs_.Release(frame.set, kind)) {
                ai_worker_->Consume(frame.set, kind);
            }
        }
    };
    const double present_s = SecondsNow();
    const double late_ms = (present_s - frame.due) * 1000.0;
    const double ready_late_ms = (frame.ready_ms - frame.due) * 1000.0;
    const double steady_ms = SteadyNowMs();
    const double decode_age_ms = frame.decoded_ms > 0.0 ? steady_ms - frame.decoded_ms : 0.0;
    const double source_age_ms = frame.source_ms > 0.0 ? steady_ms - frame.source_ms : 0.0;
    const char* cause = "none";
    if (late_ms > 5.0) {
        if (ready_late_ms > 5.0) {
            if (frame.nr_ms >= frame.sr_ms && frame.nr_ms >= frame.fg_ms &&
                frame.nr_ms > 2.0) {
                cause = "nr";
            } else if (frame.fg_ms >= frame.sr_ms && frame.fg_ms > 2.0) {
                cause = "fg";
            } else if (frame.sr_ms > 2.0) {
                cause = "sr";
            } else {
                cause = "submit";
            }
        } else if (source_age_ms > frame.interval_ms * 2.0) {
            cause = "source";
        } else {
            cause = "scheduler";
        }
    }
    if (brp::diag::FrameDiagEnabled()) {
        fg_pair_late_.Add(std::max(0.0, late_ms));
        fg_ready_late_.Add(std::max(0.0, ready_late_ms));
        fg_frame_age_.Add(std::max(0.0, decode_age_ms));
        fg_stage_nr_.Add(std::max(0.0, frame.nr_ms));
        fg_stage_sr_.Add(std::max(0.0, frame.sr_ms));
        fg_stage_fg_.Add(std::max(0.0, frame.fg_ms));
        if (late_ms > 5.0) {
            ++fg_deadline_misses_;
            if (std::strcmp(cause, "nr") == 0) {
                ++fg_late_nr_;
            } else if (std::strcmp(cause, "fg") == 0) {
                ++fg_late_fg_;
            } else if (std::strcmp(cause, "sr") == 0) {
                ++fg_late_sr_;
            } else if (std::strcmp(cause, "submit") == 0) {
                ++fg_late_submit_;
            } else if (std::strcmp(cause, "source") == 0) {
                ++fg_late_source_;
            } else {
                ++fg_late_scheduler_;
            }
        }
        static const bool trace = std::getenv("BRP_FG_TRACE") != nullptr;
        if (trace || late_ms > 8.0) {
            LogPrintf(LogLevel::Info,
                      "fgtrace: id=%llu gen=%d pair=%llu due=%.3f pres=%.3f "
                      "late=%.2f ready_late=%.2f age_dec=%.2f age_src=%.2f "
                      "nr=%.2f sr=%.2f fg=%.2f q=%zu slots=%d cause=%s",
                      static_cast<unsigned long long>(frame.frame_id),
                      frame.generated ? 1 : 0,
                      static_cast<unsigned long long>(frame.pair), frame.due, present_s,
                      late_ms, ready_late_ms, decode_age_ms, source_age_ms,
                      frame.nr_ms, frame.sr_ms, frame.fg_ms, fg_pending_.size(),
                      frame.slots, cause);
        }
    }
    if (!frame.shared) {
        if (!frame.generated) {
            ++fg_pairs_aborted_;
            ++fg_real_drops_;
            release_dropped_worker_set();
        } else {
            ++fg_generated_drops_;
        }
        ++fg_pairs_dropped_;
        return false;
    }
    const int width = fg_dx12_w_ > 0 ? fg_dx12_w_ : video_frame_.width;
    const int height = fg_dx12_h_ > 0 ? fg_dx12_h_ : video_frame_.height;
    if (width <= 0 || height <= 0) {
        if (!frame.generated) {
            ++fg_pairs_aborted_;
            ++fg_real_drops_;
            release_dropped_worker_set();
        } else {
            ++fg_generated_drops_;
        }
        ++fg_pairs_dropped_;
        return false;
    }
    if (!stream_dx12_->DrawShared(frame.shared, width, height, video_frame_.pq)) {
        if (!frame.generated) {
            ++fg_pairs_aborted_;
            ++fg_real_drops_;
            release_dropped_worker_set();
        } else {
            ++fg_generated_drops_;
        }
        ++fg_pairs_dropped_;
        return false;
    }
    if (!frame.generated) {
        ++fg_pairs_completed_;
        if (ai_worker_active_ && ai_worker_) {
            // The real frame is the last frame of a worker pair. Only now may
            // the worker reuse that output set.
            const std::int32_t kind = static_cast<std::int32_t>(
                brp::media::aiipc::PairKind::FrameGeneration);
            if (worker_outputs_.Release(frame.set, kind)) {
                ai_worker_->Consume(frame.set, kind);
            }
        }
        if (brp::diag::FrameDiagEnabled()) {
            fg_gate_wait_.Add(std::max(0.0, (now_ - frame.queued_at) * 1000.0));
        }
    }
    if (now_ - frame.due > 0.005) {
        ++fg_due_late_;
    }
    ++fg_due_presented_;
    present_frame_ = true;
    RecordVideoShown();
    return true;
}

bool NextApp::EnsureNr(int width, int height) {
    if (nr_failed_) {
        return false;
    }
    if (nr_ready_ && width == nr_w_ && height == nr_h_) {
        return true;
    }
    if (nr_ready_) {
        StopNr();
    }
    if (!settings_.ai.neural_render) {
        return false;
    }
    if (width > 2560 || height > 1440) {
        Toast(L"Neural render is capped at 2560x1440", true);
        nr_failed_ = true;
        return false;
    }
    std::filesystem::path dir;
    if (const char* env = std::getenv("BRP_NR_DIR")) {
        dir = std::filesystem::path(env);
    }
    // SystemInfo already resolves the same directory that DLSS-G uses. Reuse
    // it so the standalone NR path cannot disagree with the native generator
    // about where the NGX runtime lives (the old exe-relative candidate was
    // one directory short for build-perf\\Release).
    if (dir.empty() && !system_.nr_dir.empty()) {
        dir = std::filesystem::path(system_.nr_dir);
    }
    const std::filesystem::path exe_dir(system_.exe_dir);
    if (dir.empty()) {
        const std::filesystem::path candidates[] = {
            exe_dir / "nr" / "native",
            exe_dir / "neuralscreen" / "native",
            exe_dir / ".." / ".." / "third_party" / "neuralscreen" / "native",
        };
        for (const auto& candidate : candidates) {
            std::error_code ec;
            if (std::filesystem::exists(candidate / "nvngx.dll", ec) &&
                std::filesystem::exists(candidate / "nvngx_dlssnr.dll", ec)) {
                dir = candidate;
                break;
            }
        }
    }
    if (dir.empty()) {
        std::error_code ec;
        const std::filesystem::path cwd = std::filesystem::current_path(ec);
        if (!ec) {
            const std::filesystem::path candidate =
                cwd / "third_party" / "neuralscreen" / "native";
            if (std::filesystem::exists(candidate / "nvngx.dll", ec) &&
                std::filesystem::exists(candidate / "nvngx_dlssnr.dll", ec)) {
                dir = candidate;
            }
        }
    }
    if (dir.empty()) {
        LogPrintf(LogLevel::Warning, "[next] neural render runtime missing");
        Toast(L"Neural render runtime missing (nr\\native)", true);
        nr_failed_ = true;
        return false;
    }
    brp::media::NvDlssnr::Options options = NeuralOptionsFrom(settings_.ai);

    if (NrAsyncEnabled() && stream_dx12_) {
        nr_async_ = std::make_unique<brp::media::AsyncNeural>();
        std::string async_detail;
        if (nr_async_->Start((dir / "nvngx.dll").wstring(), dir.wstring(), width,
                             height, options, async_detail)) {
            nr_ready_ = true;
            nr_w_ = width;
            nr_h_ = height;
            nr_ms_ = 0.0;
            LogPrintf(LogLevel::Info,
                      "[next] neural render async ready %dx%d from %s (deadline %.1f ms)",
                      width, height, dir.string().c_str(),
                      NrAsyncDeadlineSec() * 1000.0);
            return true;
        }
        LogPrintf(LogLevel::Warning,
                  "[next] async neural render unavailable (%s); using synchronous",
                  async_detail.c_str());
        nr_async_.reset();
    }

    dlssnr_ = std::make_unique<brp::media::NvDlssnr>();
    std::string detail;
    if (!dlssnr_->Start((dir / "nvngx.dll").wstring(), dir.wstring(), width, height,
                        options, detail)) {
        LogPrintf(LogLevel::Warning, "[next] neural render: %s", detail.c_str());
        Toast(L"Neural render: " + Widen(detail), true);
        dlssnr_.reset();
        nr_failed_ = true;
        return false;
    }
    nr_ready_ = true;
    nr_w_ = width;
    nr_h_ = height;
    nr_ms_ = 0.0;
    LogPrintf(LogLevel::Info, "[next] neural render ready %dx%d from %s", width, height,
              dir.string().c_str());
    return true;
}

void NextApp::StopNr() {
    nr_awaiting_ = false;
    nr_deadline_at_ = -1.0;
    if (nr_async_) {
        nr_async_->Stop();
        nr_async_.reset();
    }
    if (dlssnr_) {
        dlssnr_->Stop();
        dlssnr_.reset();
    }
    nr_ready_ = false;
    nr_w_ = 0;
    nr_h_ = 0;
    if (nr_scratch_pool_) {
        // The swap in EnhanceNeural moves the frame's pool token with the
        // pooled vector, so stop must return that storage instead of dropping
        // the token with a plain vector swap.
        nr_scratch_pool_->Give(std::move(nr_scratch_));
        nr_scratch_pool_.reset();
    } else {
        std::vector<std::uint8_t>().swap(nr_scratch_);
    }
}

bool NextApp::NeuralInWorkerWanted() const {
    if (AiStagesDisabled()) {
        return false;
    }
    if (std::getenv("BRP_NR_MAIN")) {
        return false;  // diagnostic: force the standalone NR path
    }
    return settings_.ai.neural_render && settings_.ai.frame_generation &&
           settings_.ai.fg_backend == AiBackend::DlssFg &&
           !settings_.ai.SrWantsFsr(system_.gpu.nvidia);
}

bool NextApp::NrAsyncEnabled() const {
    // The async stage is functionally safe, but on this driver it measured a
    // higher frame age than the synchronous path because NR still has to finish
    // before SR/FG can start. Keep it opt-in until a one-pair lookahead stage
    // can overlap it with presentation.
    static const bool enabled = [] {
        const char* value = std::getenv("BRP_NR_ASYNC");
        return value != nullptr && value[0] != '\0' && std::atoi(value) != 0;
    }();
    return enabled;
}

double NextApp::NrAsyncDeadlineSec() const {
    static const double seconds = [] {
        const char* value = std::getenv("BRP_NR_DEADLINE_MS");
        const double ms = value != nullptr ? std::atof(value) : 10.0;
        return (ms > 0.0 ? std::min(ms, 50.0) : 10.0) / 1000.0;
    }();
    return seconds;
}

void NextApp::EnhanceNeural(media::DecodedFrame& frame) {
    if (nr_async_ && nr_async_->ready()) {
        // The DX12 presentation path owns the asynchronous NR stage.
        return;
    }
    if (dlss_fg_ && dlss_fg_->ready() && dlss_fg_->neural_in_worker()) {
        // NR runs inside the DLSS-G worker; the standalone probe is stale and
        // must not be shown as the live NR time. The worker's `fg` field is
        // the combined NR + frame-generation process time.
        nr_ms_ = 0.0;
        return;
    }
    if (AiStagesDisabled() || !settings_.ai.neural_render || nr_failed_ ||
        frame.rgba.empty() || frame.pq || frame.duplicate) {
        // HDR frames go straight through, and a repeated content frame has no
        // new detail for the network.
        return;
    }
    if (!EnsureNr(frame.width, frame.height)) {
        return;
    }
    // EnsureNr may have just started the asynchronous backend. It owns the
    // frame from here; the synchronous object does not exist in that mode.
    if (nr_async_ && nr_async_->ready()) {
        return;
    }
    if (!dlssnr_) {
        return;
    }
    std::string detail;
    const long long nr_start = brp::diag::FrameDiagEnabled() ? brp::diag::QpcNow() : 0;
    const double nr_wall_start = SecondsNow();
    const bool nr_ok = dlssnr_->Process(frame.rgba.data(), frame.width, frame.height,
                                        nr_scratch_, detail);
    stage_.nr_ms = (SecondsNow() - nr_wall_start) * 1000.0;
    if (brp::diag::FrameDiagEnabled()) {
        nr_last_ms_ = brp::diag::QpcDeltaMs(nr_start, brp::diag::QpcNow());
        nr_process_.Add(nr_last_ms_);
    }
    if (nr_ok && !nr_scratch_.empty()) {
        // The worker copied the input before writing the result. Swap in the
        // reused output vector; the old frame vector remains as the next
        // scratch buffer, so no per-frame vector allocation is needed. The
        // pool token must travel with the pooled vector, not with the frame's
        // current pixels, or disconnect could strand an outstanding lease.
        frame.rgba.swap(nr_scratch_);
        frame.cpu_pool.swap(nr_scratch_pool_);
        nr_ms_ = dlssnr_->last_ms();
    } else {
        Toast(L"Neural render stopped: " + Widen(detail), true);
        nr_failed_ = true;
        StopNr();
    }
}

void NextApp::ToggleWatch(bool watching) {
    if (watching) {
        if (!streaming_ || !streaming_->Connected()) {
            Toast(L"Connect to a console first", true);
            return;
        }
        LogVideoMemory("watch-enter", decode_device_);
        // Drop pre-watch frames so the first shown frame is current. This is a
        // diagnostic discard, not presentation policy: pre-watch frames were
        // never shown and must not increment drop/duplicate counters.
        streaming_->DiscardQueuedFrames();
        watching_ = true;
        ai_worker_failed_ = false;
        disconnect_armed_ = false;
        have_frame_ = false;
        video_frame_ = media::DecodedFrame{};
        source_frame_w_ = 0;
        source_frame_h_ = 0;
        redraw_needed_ = true;
        video_phase_ = 0.0;
        last_source_refresh_ = 0;
        hold_counts_.fill(0);
        hold_seen_.fill(0);
        hold_total_ = 0;
        content_changed_ = false;
        video_intervals_.Reset();
        present_intervals_.Reset();
        frame_age_.Reset();
        fg_pair_late_.Reset();
        fg_ready_late_.Reset();
        fg_frame_age_.Reset();
        fg_stage_nr_.Reset();
        fg_stage_sr_.Reset();
        fg_stage_fg_.Reset();
        ai_worker_delivery_.Reset();
        ai_worker_last_delivery_ms_ = 0.0;
        fg_deadline_misses_ = 0;
        fg_late_nr_ = 0;
        fg_late_fg_ = 0;
        fg_late_sr_ = 0;
        fg_late_submit_ = 0;
        fg_late_scheduler_ = 0;
        fg_late_source_ = 0;
        nr_late_skips_ = 0;
        nr_stale_results_ = 0;
        nr_awaiting_ = false;
        nr_deadline_at_ = -1.0;
        present_lost_ = 0;
        refresh_holds_rate_ = 0;
        refresh_holds_seen_ =
            stream_dx12_
                ? stream_dx12_->refresh_holds()
                : (ActivePresenter() ? ActivePresenter()->refresh_holds() : 0);
        present_refresh_seen_ =
            stream_dx12_
                ? stream_dx12_->present_refresh_count()
                : (ActivePresenter() ? ActivePresenter()->present_refresh_count() : 0);
        present_refresh_hz_ = 0.0;
        display_shown_last_ = display_shown_.load();
        display_rate_ = 0;
        stats_at_ = -1.0;
        loop_intervals_.Reset();
        last_video_shown_at_ = -1.0;
        // Keep the DLSS-G worker alive between sessions. Starting and stopping
        // it costs seconds (worker, NGX context and job object); hiding its
        // window is instant, and the next Watch resumes the same worker.
        if (dlss_fg_) {
            dlss_fg_->Hide();
        }
        fg_covering_ = false;
        fg_fps_ = 0.0;
        fg_actual_mult_ = 0;
        dlss_fg_failed_ = false;
        // DLSS SR is bound to the D3D11 device of the presenter. The stream
        // window has its own device, so the feature must be created again.
        StopFsrFg();
        fsr_fg_failed_ = false;
        if (!settings_.ai.frame_generation ||
            settings_.ai.fg_backend != AiBackend::DlssFg) {
            StopDlssFgDx12();
        }
        // Session reuse: the decode device and the DX12 surface are stable
        // across reconnects, so SR and DLSS-G can keep their NGX features.
        // Recreating them per cycle is the measured +120 MB/cycle path.
        const bool reuse_ngx = NgxReuseEnabled() && stream_dx12_ && dlss_sr_ &&
                               dlss_sr_->ready();
        LogVideoMemory("watch-before-sr-shutdown", decode_device_);
        if (dlss_sr_ && !reuse_ngx) {
            dlss_sr_->Shutdown();
        }
        LogVideoMemory("watch-after-sr-shutdown", decode_device_);
        if (fsr_) {
            fsr_->Shutdown();
        }
        fsr_provider_.clear();
        fsr_ready_ = false;
        fsr_failed_ = false;
        dlss_failed_ = false;
        dlss_process_failures_ = 0;
        fg_dx12_failed_ = false;
        if (!reuse_ngx) {
            dlss_ready_ = false;
            dlss_in_w_ = 0;
            dlss_in_h_ = 0;
        }
        HideNvidiaOverlay();
        if (!EnsureStreamSurface()) {
            watching_ = false;
            if (!engine_mode_) {
                window_->Show();
            }
            return;
        }
        LogVideoMemory("watch-surface-ready", decode_device_);
        {
            int ai_input_w = 1920;
            int ai_input_h = 1080;
            switch (settings_.streaming.input) {
                case Resolution::R1440:
                    ai_input_w = 2560;
                    ai_input_h = 1440;
                    break;
                case Resolution::R2160:
                    ai_input_w = 3840;
                    ai_input_h = 2160;
                    break;
                default:
                    break;
            }
            StartAiWorker(ai_input_w, ai_input_h);
            now_ = SecondsNow();
        }
        // The app window steps out of the way: the stream window is the only
        // video surface, with no D2D UI, no menu swapchain and no title bar.
        window_->SetCursorHidden(false);
        // In engine mode this window is the hidden legacy surface. Minimizing
        // it gave it a taskbar button, and after a disconnect that blank window
        // stayed around and could take the foreground from the shell.
        if (!engine_mode_) {
            window_->Minimize();
        }
    } else {
        watching_ = false;
        // Stop the AI worker before touching the decoder or in-process AI
        // features: it owns every enhancement allocation for this session.
        StopAiWorker();
        LogVideoMemory("unwatch-enter", decode_device_);
        have_frame_ = false;
        // Drop the standing frame before stopping the decoder: this releases
        // any GPU slot lease held by the presenter instead of keeping a
        // texture ring alive for the whole session.
        video_frame_ = media::DecodedFrame{};
        source_frame_w_ = 0;
        source_frame_h_ = 0;
        SetOverlayControl(false);
        StopNr();
        LogVideoMemory("unwatch-after-nr", decode_device_);
        if (NgxReuseEnabled() && dlss_fg_dx12_) {
            // Keep the NGX feature and its D3D12 device; only the old stream's
            // shared inputs and history are session-owned.
            SuspendDlssFgDx12();
        } else {
            StopDlssFgDx12();
        }
        LogVideoMemory("unwatch-after-fg", decode_device_);
        StopFsrFg();
        LogVideoMemory("unwatch-after-fsrfg", decode_device_);
        fsr_fg_failed_ = false;
        if (dlss_fg_) {
            dlss_fg_->Hide();
        }
        fg_covering_ = false;
        fg_fps_ = 0.0;
        fg_actual_mult_ = 0;
        if (stream_window_) {
            if (stream_window_->fullscreen()) {
                stream_window_->ExitFullscreen();
            }
            stream_window_->SetCursorHidden(false);
            stream_window_->Hide();
        }
        watch_fullscreen_ = false;
        // In engine mode the shell owns the UI and this window stays hidden:
        // restoring it here left a blank 1600x900 window over the desktop that
        // swallowed clicks after a disconnect.
        if (!engine_mode_) {
            window_->Restore();
            window_->Show();
        } else if (window_->hwnd()) {
            // A minimise request from the OS (Alt+Tab, taskbar) can still
            // surface it; make sure the stream end puts it back out of sight.
            ::ShowWindow(window_->hwnd(), SW_HIDE);
        }
        Resize();
        LogVideoMemory("unwatch-end", decode_device_);
    }
}

void NextApp::SetPadOverride(float rx, float ry, std::uint32_t buttons,
                            double seconds) {
    std::lock_guard<std::mutex> lock(pad_override_mutex_);
    pad_override_rx_ = rx;
    pad_override_ry_ = ry;
    pad_override_buttons_ = buttons;
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    pad_override_until_ =
        std::chrono::duration<double>(now).count() + std::max(0.0, seconds);
}

void NextApp::ApplyPadOverride(brp::PadState& state) {
    std::lock_guard<std::mutex> lock(pad_override_mutex_);
    if (pad_override_until_ < 0.0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    if (std::chrono::duration<double>(now).count() >= pad_override_until_) {
        pad_override_until_ = -1.0;
        return;
    }
    state.rx = pad_override_rx_;
    state.ry = pad_override_ry_;
    state.buttons |= pad_override_buttons_;
}

void NextApp::StartPadThread() {
    if (pad_run_.load()) {
        return;
    }
    pad_.SetBackend(brp::Gamepad::Backend::Auto);
    pad_run_.store(true);
    pad_thread_ = std::thread([this]() {
        using Clock = std::chrono::steady_clock;
        Clock::time_point last_haptics = Clock::now();
        Clock::time_point last_wifi = Clock::now() - std::chrono::seconds(5);
        Clock::time_point last_ping = Clock::now() - std::chrono::seconds(5);
        bool haptics_on = false;
        DWORD task_index = 0;
        HANDLE mmcss = ::AvSetMmThreadCharacteristicsW(L"Games", &task_index);
        ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        HANDLE timer = ::CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        int timer_hz = 0;
        auto apply_rate = [&](int hz) {
            if (!timer || hz == timer_hz) {
                return;
            }
            timer_hz = hz;
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(10000000LL / hz);
            ::SetWaitableTimer(timer, &due, std::max(1, 1000 / hz), nullptr, nullptr,
                              FALSE);
        };
        while (pad_run_.load()) {
            const int poll_hz = std::clamp(pad_rate_hz_.load(), 60, 1000);
            apply_rate(poll_hz);
            pad_.Poll();
            // Wi-Fi association drifts while playing. Probe off the render
            // thread and log only material changes, so a drop can be matched to
            // a signal/rate event without spamming the file.
            // Wi-Fi/ping probes are development diagnostics. At the production
            // Info level they are not even sampled, so logging cannot affect
            // the stream.
            const bool diagnostics = CurrentLogLevel() <= LogLevel::Debug;
            const auto wifi_now = Clock::now();
            if (diagnostics && wifi_now - last_wifi > std::chrono::seconds(5)) {
                last_wifi = wifi_now;
                const WifiInfo info = ProbeWifi();
                bool changed = false;
                {
                    std::lock_guard<std::mutex> lock(wifi_mutex_);
                    changed = info.connected != wifi_.connected ||
                              info.rssi_dbm != wifi_.rssi_dbm ||
                              info.channel != wifi_.channel ||
                              info.rx_rate_kbps != wifi_.rx_rate_kbps ||
                              info.tx_rate_kbps != wifi_.tx_rate_kbps ||
                              info.error != wifi_.error ||
                              info.source != wifi_.source;
                    wifi_ = info;
                }
                // While streaming, keep a 5 s time series: a drop needs the
                // signal at that moment, not just when it changed.
                if (changed || info.connected) {
                    LogDebug(FormatWifi(info));
                }
            }
            if (diagnostics && streaming_ && streaming_->Connected() &&
                wifi_now - last_ping > std::chrono::seconds(1)) {
                last_ping = wifi_now;
                const std::string host = streaming_->ActiveHost();
                ping_ms_.store(host.empty() ? -1 : PingMs(host));
            }
            if (streaming_ && streaming_->Connected()) {
                brp::PadState sent = pad_.snapshot();
                ApplyPadOverride(sent);
                streaming_->SendController(sent);
                brp::PadConsoleFeedback feedback = streaming_->Feedback();
                uint16_t left = 0;
                uint16_t right = 0;
                if (streaming_->TakeHaptics(left, right)) {
                    last_haptics = Clock::now();
                    haptics_on = true;
                    const int strength = haptic_strength_.load();
                    if (strength > 0) {
                        double scale = 1.0;
                        switch (strength) {
                            case 1: scale = 0.2; break;
                            case 2: scale = 0.5; break;
                            case 4: scale = 2.0; break;
                            case 5: scale = 5.0; break;
                            default: break;
                        }
                        const auto to_motor = [scale](uint16_t amplitude) -> uint8_t {
                            if (amplitude < 100) {
                                return 0;
                            }
                            double scaled = amplitude * scale;
                            if (scaled < 512.0) {
                                scaled = 512.0;
                            }
                            return static_cast<uint8_t>(
                                std::clamp(static_cast<int>(scaled) >> 8, 0, 255));
                        };
                        feedback.rumble = true;
                        feedback.haptics = true;
                        feedback.strong = to_motor(left);
                        feedback.weak = to_motor(right);
                        ++feedback.version;
                    }
                } else if (haptics_on &&
                           Clock::now() - last_haptics > std::chrono::milliseconds(100)) {
                    feedback.rumble = false;
                    feedback.haptics = false;
                    feedback.strong = 0;
                    feedback.weak = 0;
                    ++feedback.version;
                    haptics_on = false;
                }
                pad_.SetConsoleFeedback(feedback);
            }
            pad_.PumpOutput();
            if (timer) {
                ::WaitForSingleObject(timer, 8);
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(1000000 / poll_hz));
            }
        }
        if (timer) {
            ::CloseHandle(timer);
        }
        if (mmcss) {
            ::AvRevertMmThreadCharacteristics(mmcss);
        }
    });
}

void NextApp::StopPadThread() {
    pad_run_.store(false);
    if (pad_thread_.joinable()) {
        pad_thread_.join();
    }
    pad_.SetConsoleFeedback(brp::PadConsoleFeedback{});
    pad_.PumpOutput();
}

bool NextApp::OpenAudio() {
    if (audio_.is_open()) {
        return true;
    }
    const std::string device =
        settings_.audio.device == "default" ? std::string() : settings_.audio.device;
    if (audio_.Open(device, settings_.audio.buffer_ms)) {
        audio_note_.clear();
        LogPrintf(LogLevel::Info,
                  "audio: device=%s format=%s buffer=%dms latency=%.1fms",
                  audio_.device_name().c_str(), audio_.format_text().c_str(),
                  audio_.buffer_ms(), audio_.latency_ms());
        return true;
    }
    audio_note_ = L"Audio device unavailable";
    LogPrintf(LogLevel::Warning, "audio: open failed device=%s buffer=%dms",
              device.empty() ? "default" : device.c_str(),
              settings_.audio.buffer_ms);
    return false;
}

bool NextApp::AiWorkerEnabled() const {
    return AiWorkerRequested() && !ai_worker_failed_;
}

bool NextApp::StartAiWorker(int input_width, int input_height) {
    if (ai_worker_active_) {
        return true;
    }
    ai_worker_delivery_.Reset();
    ai_worker_last_output_frame_id_ = 0;
    const bool use_fsr = settings_.ai.SrWantsFsr(system_.gpu.nvidia);
    const bool fsr_fg = settings_.ai.frame_generation &&
                        settings_.ai.fg_backend == AiBackend::FsrFg;
    if (!AiWorkerEnabled() || !system_.gpu.nvidia ||
        !settings_.ai.super_resolution) {
        return false;
    }
    if (use_fsr) {
        // FSR SR is supported in the worker. FSR-G needs the existing motion
        // estimator and single-output-set ownership, so it stays on the proven
        // in-process path rather than shipping a lower-quality variant.
        if (!system_.fsr_sr || system_.fsr_dir.empty() || fsr_fg) {
            return false;
        }
    } else if (!system_.dlss_sr) {
        return false;
    }
    if (settings_.ai.sr_output == Resolution::Native && !stream_window_) {
        // Native output is defined by the stream window; wait until Watch has
        // created it instead of initializing the worker at the wrong size.
        return false;
    }
    if (input_width <= 0 || input_height <= 0) {
        input_width = 1920;
        input_height = 1080;
    }
    const bool dlaa = !use_fsr && (settings_.ai.sr_quality >= 5 ||
                                    settings_.ai.sr_output == Resolution::R1080);
    int out_w = input_width;
    int out_h = input_height;
    int in_w = input_width;
    int in_h = input_height;
    int quality = 5;
    if (use_fsr) {
        if (settings_.ai.sr_output == Resolution::R2160) {
            out_w = 3840;
            out_h = 2160;
        } else if (settings_.ai.sr_output == Resolution::R1440) {
            out_w = 2560;
            out_h = 1440;
        } else if (stream_window_) {
            out_w = std::max(stream_window_->width(), input_width);
            out_h = std::max(stream_window_->height(), input_height);
        }
        if (out_w <= input_width || out_h <= input_height) {
            out_w = input_width;
            out_h = input_height;
        }
        const int fsr_quality = std::clamp(settings_.ai.fsr_quality, 0, 4);
        if (fsr_quality == 0) {
            out_w = input_width;
            out_h = input_height;
            in_w = input_width;
            in_h = input_height;
        } else {
            static const float kRatio[5] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f};
            const float ratio = kRatio[fsr_quality];
            in_w = std::max(64, static_cast<int>(out_w / ratio) / 2 * 2);
            in_h = std::max(64, static_cast<int>(out_h / ratio) / 2 * 2);
            in_w = std::min(in_w, input_width);
            in_h = std::min(in_h, input_height);
        }
    } else if (!dlaa) {
        if (settings_.ai.sr_output == Resolution::R2160) {
            out_w = 3840;
            out_h = 2160;
        } else if (settings_.ai.sr_output == Resolution::R1440) {
            out_w = 2560;
            out_h = 1440;
        } else if (stream_window_) {
            out_w = std::max(stream_window_->width(), input_width);
            out_h = std::max(stream_window_->height(), input_height);
        }
        if (out_w <= input_width || out_h <= input_height) {
            out_w = input_width;
            out_h = input_height;
        }
        static const int kPercent[6] = {33, 50, 58, 66, 77, 100};
        static const int kQuality[6] = {3, 0, 1, 2, 2, 5};
        const int index = std::clamp(settings_.ai.sr_quality, 0, 5);
        const int pct = kPercent[index];
        quality = kQuality[index];
        in_w = std::max(2, (out_w * pct / 100) / 2 * 2);
        in_h = std::max(2, (out_h * pct / 100) / 2 * 2);
        in_w = std::min(in_w, input_width);
        in_h = std::min(in_h, input_height);
        if (in_w * 4 >= input_width * 3 && in_h * 4 >= input_height * 3) {
            in_w = input_width;
            in_h = input_height;
        }
    }
    int preset = 11;
    switch (settings_.ai.sr_preset) {
        case 1: preset = 11; break;
        case 2: preset = 12; break;
        case 3: preset = 13; break;
        case 4: preset = 10; break;
        default:
            if (quality == 3) {
                preset = 12;
            } else if (quality == 0) {
                preset = 13;
            } else {
                preset = 11;
            }
            break;
    }

    brp::media::AiWorkerClient::Config config;
    config.input_w = input_width;
    config.input_h = input_height;
    config.sr_in_w = in_w;
    config.sr_in_h = in_h;
    config.sr_out_w = out_w;
    config.sr_out_h = out_h;
    config.preset = preset;
    config.quality = quality;
    {
        const int candidate_cap =
            FgMultiplierCapFor(settings_, stream_unique_fps_, false);
        config.fg_multiplier = std::clamp(
            EffectiveFgMultiplierFor(settings_, stream_unique_fps_, true), 2,
            candidate_cap);
    }
    config.frame_generation = !use_fsr && settings_.ai.frame_generation &&
                              settings_.ai.fg_backend == AiBackend::DlssFg &&
                              system_.dlss_fg && !system_.dlssg_dir.empty();
    // Only the worker that owns NvDlssFg maps the proxy. The engine never
    // loads it in the worker path.
    const bool rtx50 = system_.gpu.name.find("RTX 50") != std::string::npos;
    const char* sm86_gate = std::getenv("VEYLA_AI_SM86");
    const bool sm86_enabled = sm86_gate == nullptr || std::atoi(sm86_gate) != 0;
    config.sm86_proxy = config.frame_generation && config.fg_multiplier > 2 &&
                        !rtx50 && sm86_enabled && system_.proxy_supported &&
                        !system_.proxy_dir.empty();
    config.gpu_input =
        AiWorkerGpuInputWanted() &&
        GpuInputGeometryEligible(config.sr_in_w, config.sr_in_h,
                                 config.input_w, config.input_h, out_w, out_h);
    if (streaming_) {
        // Keep the decoder and the worker in the same transport mode. The
        // fallback paths below restore true if the worker cannot start.
        streaming_->SetCpuPixels(!config.gpu_input);
    }
    config.fg_proxy_dir = system_.proxy_dir;
    config.use_fsr = use_fsr;
    config.fsr_quality = std::clamp(settings_.ai.fsr_quality, 0, 4);
    config.fsr_variant = settings_.ai.sr_model == "fsr4"
                             ? 1
                             : (settings_.ai.sr_model == "fsr3" ? 2 : 0);
    config.fsr_sharpness =
        static_cast<float>(std::clamp(settings_.ai.fsr_sharpness, 0, 100)) / 100.0f;
    config.neural_render =
        settings_.ai.neural_render &&
        NrRuntimeUsable(system_.nr_worker, system_.nr_runtime_valid) &&
        !system_.nr_dir.empty();
    config.nr_style = std::clamp(settings_.ai.neural_style, 0, 2);
    config.nr_passes = std::max(1, settings_.ai.neural_passes);
    config.nr_intensity =
        static_cast<float>(std::clamp(settings_.ai.neural_intensity, 0, 9999)) / 100.0f;
    config.nr_tone =
        static_cast<float>(std::clamp(settings_.ai.neural_tone, 0, 9999)) / 100.0f;
    config.nr_structure =
        static_cast<float>(std::clamp(settings_.ai.neural_structure, 0, 9999)) / 100.0f;
    config.nr_skin =
        static_cast<float>(std::clamp(settings_.ai.neural_skin, 0, 9999)) / 100.0f;
    config.nr_work_scale =
        static_cast<float>(std::clamp(settings_.ai.neural_scale, 1, 9999)) / 100.0f;
    const std::filesystem::path exe_dir(system_.exe_dir);
    config.worker_exe = (exe_dir / "veyla-ai-worker.exe").wstring();
    std::error_code ec;
    if (!std::filesystem::exists(config.worker_exe, ec)) {
        LogPrintf(LogLevel::Warning,
                  "[VEYLA_FIX][AI_WORKER_005] status=fallback reason=worker_missing");
        return false;
    }
    config.ngx_dir = exe_dir.wstring();
    if (!std::filesystem::exists(exe_dir / "nvngx_dlss.dll", ec)) {
        const std::filesystem::path nested = exe_dir / "nvidia-ngx" / "runtime";
        if (std::filesystem::exists(nested / "nvngx_dlss.dll", ec)) {
            config.ngx_dir = nested.wstring();
        }
    }
    config.nr_dir = system_.nr_dir;
    config.dlssg_dir = system_.dlssg_dir;
    config.fsr_dir = system_.fsr_dir;
    config.log_dir = paths_.settings_file.parent_path().wstring();
    config.session = ++ai_worker_session_;

    // The worker must own the enhancement runtimes; release any in-process
    // feature retained by the reconnect experiment before launching it.
    StopNr();
    StopDlssFgDx12();
    StopFsrFg();
    if (dlss_sr_) {
        dlss_sr_->Shutdown();
        dlss_ready_ = false;
        dlss_in_w_ = 0;
        dlss_in_h_ = 0;
    }
    if (fsr_) {
        fsr_->Shutdown();
        fsr_ready_ = false;
        fsr_provider_.clear();
    }
    ai_worker_ = std::make_unique<brp::media::AiWorkerClient>();
    std::string detail;
    const double started = SecondsNow();
    if (!ai_worker_->Start(config, detail)) {
        // A mapped but unarmed proxy can make NGX Init fail. Retry once with
        // the official 2x runtime rather than losing the whole AI worker.
        if (config.sm86_proxy) {
            LogPrintf(LogLevel::Warning,
                      "[VEYLA_FIX][AI_WORKER_005] status=proxy_retry session=%llu "
                      "reason=start_failed detail=%s",
                      static_cast<unsigned long long>(config.session),
                      detail.c_str());
            config.sm86_proxy = false;
            config.fg_multiplier = 2;
            config.fg_proxy_dir.clear();
            ai_worker_ = std::make_unique<brp::media::AiWorkerClient>();
            if (ai_worker_->Start(config, detail)) {
                LogPrintf(LogLevel::Warning,
                          "[VEYLA_FIX][AI_WORKER_005] status=official_2x session=%llu",
                          static_cast<unsigned long long>(config.session));
            }
        }
        if (!ai_worker_ || !ai_worker_->alive()) {
            ai_worker_.reset();
            ai_worker_failed_ = true;
            // The decoder may have been configured for the GPU-only path.
            // Restore CPU pixels so the in-process fallback remains usable.
            if (streaming_) {
                streaming_->SetCpuPixels(true);
            }
            LogPrintf(LogLevel::Warning,
                      "[VEYLA_FIX][AI_WORKER_005] status=fallback session=%llu "
                      "reason=start_failed duration_ms=%.1f detail=%s",
                      static_cast<unsigned long long>(config.session),
                      (SecondsNow() - started) * 1000.0, detail.c_str());
            return false;
        }
    }
    ai_worker_active_ = true;
    if (config.gpu_input && !ai_worker_->status().gpu_input) {
        // The worker did not advertise GPU input (NR/FSR geometry or an older
        // worker). Put the decoder back on the CPU path before the first frame.
        config.gpu_input = false;
        if (streaming_) {
            streaming_->SetCpuPixels(true);
        }
        LogPrintf(LogLevel::Warning,
                  "[VEYLA_FIX][AI_WORKER_011] status=gpu_input_unavailable "
                  "session=%llu",
                  static_cast<unsigned long long>(config.session));
    }
    ai_worker_pending_ = false;
    ai_worker_have_output_ = false;
    ai_worker_need_reset_ = true;
    ai_worker_output_w_ = out_w;
    ai_worker_output_h_ = out_h;
    ai_worker_sr_only_ = !config.frame_generation;
    ai_worker_fsr_ = use_fsr;
    ai_worker_deadline_at_ = -1.0;
    fg_dx12_w_ = out_w;
    fg_dx12_h_ = out_h;
    fg_dx12_failed_ = false;
    fg_pending_.clear();
    worker_outputs_.Clear();
    fg_queued_new_ = false;
    output_due_ = -1.0;
    LogPrintf(LogLevel::Info,
              "[VEYLA_FIX][AI_WORKER_005] status=active session=%llu pid=%lu input=%dx%d "
              "sr=%dx%d->%dx%d fsr=%d fg=%d mult=%d proxy=%d nr=%d gpu_input=%d "
              "startup_ms=%.1f",
              static_cast<unsigned long long>(config.session), ai_worker_->worker_pid(),
              input_width, input_height, in_w, in_h, out_w, out_h, use_fsr ? 1 : 0,
              config.frame_generation ? 1 : 0, config.fg_multiplier,
              config.sm86_proxy ? 1 : 0, config.neural_render ? 1 : 0,
              config.gpu_input ? 1 : 0, ai_worker_->startup_ms());
    LogGpuMemoryDetail("ai-worker-ready");
    return true;
}

bool NextApp::RestartAiWorker() {
    if (!ai_worker_) {
        return false;
    }
    const brp::media::AiWorkerClient::Config previous = ai_worker_->config();
    const int input_w = previous.input_w;
    const int input_h = previous.input_h;
    LogPrintf(LogLevel::Info,
              "[next] restarting AI worker for changed AI configuration "
              "(fg=%d->%d, mult=%d)",
              previous.frame_generation ? 1 : 0,
              settings_.ai.frame_generation ? 1 : 0,
              settings_.ai.fg_multiplier);
    StopAiWorker();
    ai_worker_failed_ = false;
    return StartAiWorker(input_w, input_h);
}

void NextApp::StopAiWorker() {
    if (!ai_worker_ && !ai_worker_active_) {
        return;
    }
    const std::uint64_t submitted = ai_worker_ ? ai_worker_->submitted() : 0;
    const std::uint64_t outputs = ai_worker_ ? ai_worker_->outputs() : 0;
    // Drop queued handles and the surface's opened wrappers before the client
    // closes its duplicated handles.
    fg_pending_.clear();
    worker_outputs_.Clear();
    fg_queued_new_ = false;
    output_due_ = -1.0;
    if (stream_dx12_) {
        stream_dx12_->ResetSharedCache();
    }
    if (ai_worker_) {
        ai_worker_->Stop();
        ai_worker_.reset();
    }
    ai_worker_active_ = false;
    ai_worker_pending_ = false;
    ai_worker_have_output_ = false;
    ai_worker_deadline_at_ = -1.0;
    ai_worker_last_output_frame_id_ = 0;
    ai_worker_output_ready_s_ = 0.0;
    ai_worker_pending_set_ = -1;
    ai_worker_pending_kind_ = 0;
    ai_worker_output_ = {};
    ai_worker_need_reset_ = true;
    redraw_needed_ = true;
    if (streaming_ && AiWorkerGpuInputWanted()) {
        // The in-process fallback after a worker loss needs CPU pixels.
        streaming_->SetCpuPixels(true);
    }
    LogPrintf(LogLevel::Info,
              "[VEYLA_FIX][AI_WORKER_003] status=stopped session=%llu submitted=%llu "
              "outputs=%llu",
              static_cast<unsigned long long>(ai_worker_session_),
              static_cast<unsigned long long>(submitted),
              static_cast<unsigned long long>(outputs));
    LogGpuMemoryDetail("ai-worker-stopped");
}

bool NextApp::PollAiWorker() {
    if (!ai_worker_active_ || !ai_worker_) {
        return false;
    }
    if (!ai_worker_->alive()) {
        const std::string error = ai_worker_->error();
        LogPrintf(LogLevel::Warning,
                  "[VEYLA_FIX][AI_WORKER_006] status=fallback reason=worker_exited "
                  "detail=%s",
                  error.c_str());
        StopAiWorker();
        ai_worker_failed_ = true;
        if (!ai_worker_notice_shown_) {
            ai_worker_notice_shown_ = true;
            Toast(L"AI worker stopped; using in-process enhancements", true);
        }
        return false;
    }
    brp::media::AiWorkerClient::Output output;
    if (ai_worker_->Poll(output)) {
        // Every accepted Pair owns an output set until the engine sends the
        // matching Consume. Track it before any stale/queue rejection so a
        // reset can always return it to the worker exactly once.
        worker_outputs_.Acquire(output.set, output.kind);
        const bool duplicate =
            ai_worker_last_output_frame_id_ != 0 &&
            output.frame_id <= ai_worker_last_output_frame_id_;
        if (output.frame_id != ai_worker_frame_id_ || duplicate) {
            LogPrintf(LogLevel::Warning,
                      "[VEYLA_FIX][AI_SESSION_008] status=stale_result frame=%llu "
                      "last=%llu expected=%llu duplicate=%d",
                      static_cast<unsigned long long>(output.frame_id),
                      static_cast<unsigned long long>(ai_worker_last_output_frame_id_),
                      static_cast<unsigned long long>(ai_worker_frame_id_),
                      duplicate ? 1 : 0);
            // A stale pair whose set is not queued would otherwise leak one of
            // the worker's three output sets. Never consume a set that is still
            // in fg_pending_; its real frame owns the release.
            const bool set_queued = std::any_of(
                fg_pending_.begin(), fg_pending_.end(),
                [&](const FgPending& pending) {
                    return pending.worker_pair && pending.set == output.set;
                });
            if (!set_queued && worker_outputs_.Release(output.set, output.kind)) {
                ai_worker_->Consume(output.set, output.kind);
            }
            return false;
        }
        ai_worker_last_output_frame_id_ = output.frame_id;
        ai_worker_output_ = output;
        ai_worker_output_ready_s_ = SecondsNow();
        ai_worker_have_output_ = true;
        ai_worker_pending_ = false;
        ai_worker_deadline_at_ = -1.0;
        ai_worker_gpu_failures_ = 0;
        ai_worker_gpu_failure_at_ = 0.0;
        ai_worker_last_delivery_ms_ =
            ai_worker_submit_steady_ms_ > 0.0
                ? output.received_ms - ai_worker_submit_steady_ms_
                : 0.0;
        // Keep the readiness histogram control-grade even when verbose frame
        // diagnostics are off. The first eight outputs include NGX/NR warm-up,
        // so reset right after the eighth sample; steady state starts clean.
        ai_worker_delivery_.Add(std::max(0.0, ai_worker_last_delivery_ms_));
        if (ai_worker_->outputs() == 8) {
            ai_worker_delivery_.Reset();
        }
        if (ai_worker_->outputs() == 1) {
            LogPrintf(LogLevel::Info,
                      "[VEYLA_FIX][AI_WORKER_010] status=first_output session=%llu "
                      "frame=%llu latency_ms=%.1f startup_ms=%.1f",
                      static_cast<unsigned long long>(ai_worker_->session()),
                      static_cast<unsigned long long>(output.frame_id),
                      std::max(0.0, (now_ - stage_.pull_ms) * 1000.0),
                      ai_worker_->startup_ms());
        }
        return true;
    }
    std::uint64_t gpu_error_frame = 0;
    if (ai_worker_ && ai_worker_->ConsumeGpuError(gpu_error_frame)) {
        // The worker rejected one GPU input (for example a retired shared
        // handle) but is still alive with its NGX state intact. Drop this
        // frame and retry; only a run of failures downgrades the session.
        const double now = SecondsNow();
        if (ai_worker_gpu_failure_at_ > 0.0 &&
            now - ai_worker_gpu_failure_at_ > 5.0) {
            ai_worker_gpu_failures_ = 0;
        }
        ai_worker_gpu_failure_at_ = now;
        ++ai_worker_gpu_failures_;
        ai_worker_pending_ = false;
        ai_worker_have_output_ = false;
        ai_worker_deadline_at_ = -1.0;
        ai_worker_need_reset_ = true;
        if (ai_worker_gpu_failures_ < 3) {
            LogPrintf(LogLevel::Warning,
                      "[VEYLA_FIX][AI_WORKER_011] status=gpu_input_retry "
                      "frame=%llu failures=%d",
                      static_cast<unsigned long long>(gpu_error_frame),
                      ai_worker_gpu_failures_);
            return false;
        }
        ai_worker_->SetGpuInputEnabled(false);
        if (streaming_) {
            streaming_->SetCpuPixels(true);
        }
        LogPrintf(LogLevel::Warning,
                  "[VEYLA_FIX][AI_WORKER_011] status=gpu_input_fallback "
                  "frame=%llu failures=%d",
                  static_cast<unsigned long long>(gpu_error_frame),
                  ai_worker_gpu_failures_);
        return false;
    }
    if (ai_worker_pending_ && now_ >= ai_worker_deadline_at_) {
        LogPrintf(LogLevel::Warning,
                  "[VEYLA_FIX][AI_IPC_007] status=timeout frame=%llu elapsed_ms=%.1f",
                  static_cast<unsigned long long>(ai_worker_frame_id_),
                  std::max(0.0, (now_ - stage_.pull_ms) * 1000.0));
        if (ai_worker_) {
            ai_worker_->Kill();
        }
        StopAiWorker();
        ai_worker_failed_ = true;
        return false;
    }
    return false;
}

void NextApp::SubmitAiWorker(const media::DecodedFrame& frame) {
    if (!ai_worker_active_ || !ai_worker_) {
        return;
    }
    std::string detail;
    const bool recovery_reset = frame.frames_lost > 0 || frame.recovered;
    const bool reset = ai_worker_need_reset_ || recovery_reset;
    if (recovery_reset) {
        LogPrintf(LogLevel::Info,
                  "[next] AI history reset after transport recovery frame=%llu "
                  "lost=%d recovered=%d",
                  static_cast<unsigned long long>(frame.id), frame.frames_lost,
                  frame.recovered ? 1 : 0);
    }
    if (!ai_worker_->Submit(frame, reset, detail)) {
        const bool gpu_transport =
            ai_worker_->config().gpu_input &&
            (frame.gpu_shared || detail.find("leased") != std::string::npos);
        if (gpu_transport) {
            // A retired decoder ring can leave one in-flight frame with a
            // closed handle. Drop that frame, keep the worker alive, and let
            // the next frame use the new ring. Only a run of failures disables
            // the zero-copy path for the session.
            const double now = SecondsNow();
            if (ai_worker_gpu_failure_at_ > 0.0 &&
                now - ai_worker_gpu_failure_at_ > 5.0) {
                ai_worker_gpu_failures_ = 0;
            }
            ai_worker_gpu_failure_at_ = now;
            ++ai_worker_gpu_failures_;
            if (ai_worker_gpu_failures_ < 3) {
                ai_worker_need_reset_ = true;
                LogPrintf(LogLevel::Warning,
                          "[VEYLA_FIX][AI_WORKER_011] status=gpu_input_retry "
                          "frame=%llu failures=%d detail=%s",
                          static_cast<unsigned long long>(frame.id),
                          ai_worker_gpu_failures_, detail.c_str());
                return;
            }
            ai_worker_->SetGpuInputEnabled(false);
            if (streaming_) {
                streaming_->SetCpuPixels(true);
            }
            ai_worker_need_reset_ = true;
            LogPrintf(LogLevel::Warning,
                      "[VEYLA_FIX][AI_WORKER_011] status=gpu_input_fallback "
                      "frame=%llu failures=%d detail=%s",
                      static_cast<unsigned long long>(frame.id),
                      ai_worker_gpu_failures_, detail.c_str());
            return;
        }
        LogPrintf(LogLevel::Warning,
                  "[VEYLA_FIX][AI_WORKER_006] status=fallback reason=submit_failed "
                  "frame=%llu detail=%s",
                  static_cast<unsigned long long>(frame.id), detail.c_str());
        StopAiWorker();
        ai_worker_failed_ = true;
        return;
    }
    ai_worker_gpu_failures_ = 0;
    ai_worker_gpu_failure_at_ = 0.0;
    ai_worker_need_reset_ = false;
    ai_worker_pending_ = true;
    ai_worker_frame_id_ = frame.id;
    ai_worker_submit_steady_ms_ = SteadyNowMs();
    // StartAiWorker can block for several seconds; never derive a deadline from
    // the pre-block presentation clock. The first evaluated frame includes
    // NGX/NR warm-up, so it gets a bounded 3 s budget. Steady state uses the
    // measured P95 delivery plus one output step, clamped to the old 250 ms
    // ceiling. If a pair is already queued, the worker's output is not needed
    // until that pair's real-frame deadline, so extend the submission window
    // by the pair's need-by time instead of timing out during ordinary overlap.
    const double now = SecondsNow();
    const std::uint64_t outputs = ai_worker_ ? ai_worker_->outputs() : 0;
    double budget = 0.25;
    if (outputs == 0) {
        budget = 3.0;
    } else if (outputs < 8) {
        budget = 1.5;
    } else if (ai_worker_) {
        const double p95 = ai_worker_delivery_.Percentile(0.95);
        const int slots = std::max(2, ai_worker_->status().effective_multiplier);
        const double step_ms =
            last_fg_interval_ms_ > 0.0
                ? last_fg_interval_ms_ / static_cast<double>(slots)
                : 8.0;
        if (p95 > 0.0) {
            budget = std::clamp((6.0 * p95 + step_ms) / 1000.0, 0.08, 0.25);
        }
    }
    const double need_by = fg_pending_.empty() ? now : fg_pending_.back().due;
    ai_worker_deadline_at_ = std::max(now + budget, need_by + budget);
}

void NextApp::PrefetchAiWorker() {
    if (!ai_worker_active_ || !ai_worker_ || ai_worker_pending_ ||
        ai_worker_have_output_) {
        return;
    }
    media::DecodedFrame frame;
    bool have_unique = false;
    // A 30 fps game in a 60 fps container leaves a repeat between every pair.
    // Skip those while the current pair is presenting so the one-pair lookahead
    // can actually feed the worker; the normal path would discard them later.
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (!PullFrame(frame)) {
            return;
        }
        if (!frame.duplicate && !frame.pq) {
            have_unique = true;
            break;
        }
    }
    if (!have_unique) {
        return;
    }
    video_frame_ = std::move(frame);
    have_frame_ = true;
    stage_ = FrameStage{};
    stage_.id = video_frame_.id;
    stage_.source_ms = video_frame_.source_ms;
    stage_.decoded_ms = video_frame_.decoded_ms;
    stage_.pull_ms = SecondsNow();
    SubmitAiWorker(video_frame_);
}

bool NextApp::EnsureDlssSr(int input_width, int input_height) {
    if (AiStagesDisabled() || !settings_.ai.super_resolution || !system_.dlss_sr ||
        dlss_failed_) {
        return false;
    }
    // NVIDIA's quality ladder is a render-scale ladder. The console frame is
    // downscaled to the selected percentage first, then DLSS reconstructs the
    // target. DLAA stays at 100% and an explicit 1080p output is native AA.
    const bool dlaa = settings_.ai.sr_quality >= 5 ||
                      settings_.ai.sr_output == Resolution::R1080;
    int out_w = input_width;
    int out_h = input_height;
    int in_w = input_width;
    int in_h = input_height;
    int quality = 5;
    if (!dlaa) {
        if (settings_.ai.sr_output == Resolution::R2160) {
            out_w = 3840;
            out_h = 2160;
        } else if (settings_.ai.sr_output == Resolution::R1440) {
            out_w = 2560;
            out_h = 1440;
        } else if (stream_window_) {
            out_w = std::max(stream_window_->width(), input_width);
            out_h = std::max(stream_window_->height(), input_height);
        }
        if (out_w <= input_width || out_h <= input_height) {
            out_w = input_width;
            out_h = input_height;
        }
        static const int kPercent[6] = {33, 50, 58, 66, 77, 100};
        // NVSDK_NGX_PerfQuality_Value 4 (Ultra Quality) was retired with DLSS
        // 2.x: CreateFeature rejects it with FAIL_UnsupportedParameter, which
        // silently disabled SR for the "Max" preset. The explicit sizes set on
        // the feature decide the ratio, so MaxQuality is the right hint for
        // both 66 % and 77 %.
        static const int kQuality[6] = {3, 0, 1, 2, 2, 5};
        const int index = std::clamp(settings_.ai.sr_quality, 0, 5);
        const int pct = kPercent[index];
        quality = kQuality[index];
        in_w = std::max(2, (out_w * pct / 100) / 2 * 2);
        in_h = std::max(2, (out_h * pct / 100) / 2 * 2);
        in_w = std::min(in_w, input_width);
        in_h = std::min(in_h, input_height);
        // The console frame is 1920x1080. When the requested render size is
        // within 75 % of it, feed the decoded frame directly instead of
        // spending 3-4 ms on a CPU downscale: DLSS uses the explicit feature
        // sizes, not the percentage label, to decide the ratio.
        if (in_w * 4 >= input_width * 3 && in_h * 4 >= input_height * 3) {
            in_w = input_width;
            in_h = input_height;
        }
    }
    if (!dlss_sr_) {
        dlss_sr_ = std::make_unique<brp::media::NvDlssSr>();
    }
    if (!dlss_sr_->runtime_loaded()) {
        // The production worker maps the proxy itself. This lazy load covers
        // the in-process fallback only; it must happen before NGX init.
        if (!ai_worker_active_ && !brp::media::DlssgProxyLoaded() &&
            settings_.ai.frame_generation &&
            settings_.ai.fg_backend == AiBackend::DlssFg &&
            EffectiveFgMultiplier() > 2 && system_.proxy_supported &&
            !system_.proxy_dir.empty()) {
            std::string proxy_detail;
            if (brp::media::EnsureDlssgProxyReady(system_.proxy_dir, 2500,
                                                  proxy_detail)) {
                LogPrintf(LogLevel::Info,
                          "[next] in-process DLSS-G MFG proxy ready");
            } else {
                LogPrintf(LogLevel::Warning,
                          "[next] in-process DLSS-G proxy unavailable: %s",
                          proxy_detail.c_str());
            }
        }
        std::filesystem::path directory(system_.exe_dir);
        if (!std::filesystem::exists(directory / "nvngx_dlss.dll")) {
            const std::filesystem::path nested =
                directory / "nvidia-ngx" / "runtime";
            if (std::filesystem::exists(nested / "nvngx_dlss.dll")) {
                directory = nested;
            }
        }
        std::string detail;
        if (!dlss_sr_->LoadRuntime(directory.wstring(), detail)) {
            dlss_failed_ = true;
            LogPrintf(LogLevel::Warning, "[next] DLSS runtime: %s", detail.c_str());
            Toast(L"DLSS runtime: " + Widen(detail), true);
            return false;
        }
    }
    std::string detail;
    // DLSS model preset. K is the transformer default for DLAA/Quality, M is
    // the DLSS 4.5 performance model, L the ultra-performance model; J is the
    // older transformer for less ghosting. Auto follows NVIDIA's mapping.
    int preset = 11;
    switch (settings_.ai.sr_preset) {
        case 1: preset = 11; break;  // K
        case 2: preset = 12; break;  // L
        case 3: preset = 13; break;  // M
        case 4: preset = 10; break;  // J
        default:
            if (quality == 3) {
                preset = 12;  // Ultra Performance
            } else if (quality == 0) {
                preset = 13;  // Performance
            } else {
                preset = 11;  // DLAA / Balanced / Quality
            }
            break;
    }
    // Per-frame fast path: the live feature already has this exact geometry,
    // preset and quality. Only a reconnect/resolution/settings change reaches
    // the recreate path below.
    if (dlss_sr_->Matches(in_w, in_h, out_w, out_h, preset, quality)) {
        dlss_ready_ = true;
        dlss_in_w_ = input_width;
        dlss_in_h_ = input_height;
        return true;
    }
    ID3D11Device* sr_device =
        decode_device_ ? decode_device_ : (ActivePresenter() ? ActivePresenter()->device() : nullptr);
    ID3D11DeviceContext* sr_context =
        decode_context_ ? decode_context_
                        : (ActivePresenter() ? ActivePresenter()->context() : nullptr);
    if (!sr_device || !sr_context) {
        dlss_failed_ = true;
        Toast(L"DLSS SR: no D3D11 device for the shared textures", true);
        return false;
    }
    // Reinitializing closes the old shared output handles. Drop the surface's
    // opened wrappers and the generator's cached SR inputs before a recycled
    // HANDLE value can point at a stale texture; this also waits for the last
    // submitted command list. The matching path must not clear them.
    const bool recreate = !dlss_sr_->Matches(in_w, in_h, out_w, out_h, preset, quality);
    if (recreate) {
        if (stream_dx12_) {
            stream_dx12_->ResetSharedCache();
        }
        if (dlss_fg_dx12_) {
            dlss_fg_dx12_->InvalidateSharedInputs();
        }
    }
    LogVideoMemory("sr-before-init", decode_device_);
    // NGX can return OutOfDate for a few hundred milliseconds after a stream
    // reconnect tears down the previous feature. That is transient; marking
    // DLSS permanently failed here used to disable SR for the whole session
    // and silently fall back to 1080p frame generation. Retry before giving up.
    bool initialised = false;
    for (int attempt = 0; attempt < 3 && !initialised; ++attempt) {
        detail.clear();
        initialised = dlss_sr_->Initialize(sr_device, sr_context, in_w, in_h, out_w,
                                           out_h, preset, quality, detail);
        if (!initialised) {
            if (detail.empty()) {
                detail = "NGX initialization failed";
            }
            ::Sleep(120);
        }
    }
    if (!initialised) {
        dlss_failed_ = true;
        LogPrintf(LogLevel::Warning,
                  "[next] DLSS SR init %dx%d -> %dx%d preset %d quality %d: %s", in_w,
                  in_h, out_w, out_h, preset, quality, detail.c_str());
        Toast(L"DLSS SR: " + Widen(detail), true);
        return false;
    }
    dlss_process_failures_ = 0;
    dlss_ready_ = true;
    dlss_in_w_ = input_width;
    dlss_in_h_ = input_height;
    LogGpuMemoryDetail("sr-ready");
    LogVideoMemory("sr-ready", decode_device_);
    return true;
}

void NextApp::UpdateGlobalMotion(int width, int height, int out_width,
                                 int out_height, bool apply_vector,
                                 float* motion_out_x, float* motion_out_y) {
    if (motion_out_x) {
        *motion_out_x = 0.0f;
    }
    if (motion_out_y) {
        *motion_out_y = 0.0f;
    }
    if ((!dlss_fg_dx12_ && !motion_out_x) || video_frame_.rgba.empty() || width < 32 ||
        height < 32 || out_width <= 0 || out_height <= 0) {
        return;
    }
    const int lw = std::min(320, width);
    const int lh = std::max(16, height * lw / width);
    if (motion_w_ != lw || motion_h_ != lh) {
        motion_w_ = lw;
        motion_h_ = lh;
        motion_low_.resize(static_cast<std::size_t>(lw) * lh);
        motion_prev_.clear();
    }
    const int step_x = std::max(1, width / lw);
    const int step_y = std::max(1, height / lh);
    const std::uint8_t* pixels = video_frame_.rgba.data();
    for (int y = 0; y < lh; ++y) {
        const std::uint8_t* row =
            pixels + static_cast<std::size_t>(y * step_y) * width * 4;
        for (int x = 0; x < lw; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x * step_x) * 4;
            motion_low_[static_cast<std::size_t>(y) * lw + x] =
                static_cast<std::uint8_t>((77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8);
        }
    }
    if (motion_prev_.size() != motion_low_.size()) {
        motion_prev_ = motion_low_;
        if (dlss_fg_dx12_) {
            dlss_fg_dx12_->SetGlobalMotion(0.0f, 0.0f, true);
        }
        return;
    }
    auto sad = [&](int dx, int dy, int stride) -> long long {
        long long sum = 0;
        int samples = 0;
        const int y0 = std::max(0, dy);
        const int y1 = std::min(lh, lh + dy);
        const int x0 = std::max(0, dx);
        const int x1 = std::min(lw, lw + dx);
        for (int y = y0; y < y1; y += stride) {
            const int py = y - dy;
            for (int x = x0; x < x1; x += stride) {
                const int px = x - dx;
                sum += std::abs(static_cast<int>(motion_low_[y * lw + x]) -
                                static_cast<int>(motion_prev_[py * lw + px]));
                ++samples;
            }
        }
        const int minimum = (lw * lh) / (stride * stride * 8);
        return samples >= minimum ? (sum * 1000) / samples : (1LL << 60);
    };
    int best_dx = 0;
    int best_dy = 0;
    long long best = 1LL << 62;
    for (int dy = -4; dy <= 4; ++dy) {
        for (int dx = -4; dx <= 4; ++dx) {
            const long long score = sad(dx * 3, dy * 3, 3);
            if (score < best) {
                best = score;
                best_dx = dx * 3;
                best_dy = dy * 3;
            }
        }
    }
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            const long long score = sad(best_dx + dx, best_dy + dy, 2);
            if (score < best) {
                best = score;
                best_dx += dx;
                best_dy += dy;
            }
        }
    }
    const float sx = static_cast<float>(best_dx) * width / lw;
    const float sy = static_cast<float>(best_dy) * height / lh;
    const float out_dx = sx * out_width / width;
    const float out_dy = sy * out_height / height;
    const float shift = std::sqrt(out_dx * out_dx + out_dy * out_dy);
    // OFA estimates the motion field itself. A false "cut" reset during a fast
    // pan disables interpolation and makes the output visibly drop to the
    // source rate; only a real scene change needs a reset, and the runtime
    // handles that without a second guess here.
    const bool reliable = true;
    motion_shift_sum_ += shift;
    if (shift > motion_shift_max_) {
        motion_shift_max_ = shift;
    }
    if (!reliable) {
        ++motion_bad_;
    }
    ++motion_samples_;
    if (motion_out_x) {
        *motion_out_x = out_dx;
    }
    if (motion_out_y) {
        *motion_out_y = out_dy;
    }
    if (dlss_fg_dx12_) {
        if (apply_vector) {
            dlss_fg_dx12_->SetGlobalMotion(out_dx, out_dy, reliable);
        } else {
            // OFA estimates the field itself; only the reliability flag is used.
            dlss_fg_dx12_->SetGlobalMotion(0.0f, 0.0f, reliable);
        }
    }
    motion_prev_ = motion_low_;
}

bool NextApp::EnsureDlssFgDx12(int width, int height) {
    if (AiStagesDisabled() || FrameGenerationDisabledForDiag() ||
        !settings_.ai.frame_generation ||
        settings_.ai.fg_backend != AiBackend::DlssFg) {
        return false;
    }
    if (settings_.ai.SrWantsFsr(system_.gpu.nvidia)) {
        // DLSS-G is only valid next to DLSS SR. The UI blocks the pair, but a
        // config from an older build must not reach the generator either.
        return false;
    }
    if (!settings_.ai.super_resolution) {
        // Frame generation is defined as a companion to DLSS SR; without the
        // upscaler the generator has no shared input and must stay off.
        return false;
    }
    if (fg_dx12_failed_) {
        return false;
    }
    int multiplier = EffectiveFgMultiplier();
    const bool proxy_ready = brp::media::DlssgProxyReady();
    const bool rtx50 = system_.gpu.name.find("RTX 50") != std::string::npos;
    // The proxy is mandatory above 2x on SM75/SM86. If it did not arm, run the
    // official 2x path instead of asking the driver for a multiplier it will
    // not generate.
    if (multiplier > 2 && !rtx50 && !proxy_ready) {
        multiplier = 2;
    }
    if (dlss_fg_dx12_ && dlss_fg_dx12_->available() && fg_dx12_w_ == width &&
        fg_dx12_h_ == height &&
        dlss_fg_dx12_->requested_multiplier() == multiplier) {
        if (dlss_fg_dx12_->session_suspended()) {
            fg_dx12_reset_ = true;
        }
        return true;
    }
    if (width <= 0 || height <= 0) {
        return false;
    }
    StopDlssFgDx12();
    if (!system_.gpu.nvidia || !system_.dlss_fg || system_.dlssg_dir.empty()) {
        fg_dx12_failed_ = true;
        Toast(L"DLSS-G runtime missing", true);
        return false;
    }
    if (!decode_device_) {
        fg_dx12_failed_ = true;
        Toast(L"DLSS-G needs the decode device", true);
        return false;
    }
    dlss_fg_dx12_ = std::make_unique<brp::media::NvDlssFg>();
    std::string detail;
    const bool official_only = !rtx50 && !proxy_ready;
    if (!dlss_fg_dx12_->Start(decode_device_, system_.dlssg_dir, width, height, multiplier,
                              detail,
                              dlss_sr_ ? dlss_sr_->device12() : nullptr,
                              official_only)) {
        dlss_fg_dx12_.reset();
        fg_dx12_failed_ = true;
        LogPrintf(LogLevel::Warning, "[next] native DLSS-G: %s", detail.c_str());
        Toast(L"DLSS-G: " + Widen(detail), true);
        return false;
    }
    fg_dx12_w_ = width;
    fg_dx12_h_ = height;
    fg_pending_.clear();
    fg_dx12_reset_ = true;
    LogGpuMemoryDetail("fg-ready");
    LogVideoMemory("fg-ready", decode_device_);
    const int effective = dlss_fg_dx12_->effective_multiplier();
    const int requested = dlss_fg_dx12_->requested_multiplier();
    LogPrintf(LogLevel::Info,
              "[next] native DLSS-G %dx at %dx%d (%d generated, max %dx)%s",
              effective, width, height, dlss_fg_dx12_->actual_generated(),
              dlss_fg_dx12_->max_multiplier(),
              requested != effective ? " requested multiplier clamped" : "");
    if (requested != effective) {
        LogPrintf(LogLevel::Info,
                  "[next] native DLSS-G: %dx requested, %dx is the driver maximum",
                  requested, effective);
    }
    Toast(std::to_wstring(effective) + L"x DLSS-G active (DX12)" +
          (requested != effective ? L", driver max" : L""));
    return true;
}

bool NextApp::EnsureFsr(int input_width, int input_height) {
    if (!settings_.ai.super_resolution || !system_.fsr_sr || fsr_failed_) {
        return false;
    }
    int out_w = input_width;
    int out_h = input_height;
    if (settings_.ai.sr_output == Resolution::R2160) {
        out_w = 3840;
        out_h = 2160;
    } else if (settings_.ai.sr_output == Resolution::R1440) {
        out_w = 2560;
        out_h = 1440;
    } else if (stream_window_) {
        // Native = the stream window (or the fullscreen scanout) size.
        out_w = std::max(stream_window_->width(), input_width);
        out_h = std::max(stream_window_->height(), input_height);
    }
    if (out_w <= input_width || out_h <= input_height) {
        out_w = input_width;
        out_h = input_height;
    }
    const int quality = std::clamp(settings_.ai.fsr_quality, 0, 4);
    int in_w = out_w;
    int in_h = out_h;
    if (quality == 0) {
        // Native AA: no upscale, input and output are the decoded frame.
        out_w = input_width;
        out_h = input_height;
        in_w = input_width;
        in_h = input_height;
    } else {
        static const float kRatio[5] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f};
        const float ratio = kRatio[quality];
        in_w = std::max(64, static_cast<int>(out_w / ratio) / 2 * 2);
        in_h = std::max(64, static_cast<int>(out_h / ratio) / 2 * 2);
        in_w = std::min(in_w, input_width);
        in_h = std::min(in_h, input_height);
    }
    if (fsr_ready_ && fsr_in_w_ == input_width && fsr_in_h_ == input_height &&
        fsr_out_w_ == out_w && fsr_out_h_ == out_h && fsr_quality_ == quality) {
        return true;
    }
    if (!fsr_) {
        fsr_ = std::make_unique<brp::media::AmdFsr>();
    }
    if (!fsr_->runtime_loaded()) {
        std::string detail;
        if (!fsr_->LoadRuntime(system_.fsr_dir, detail)) {
            fsr_failed_ = true;
            LogPrintf(LogLevel::Warning, "[next] FSR runtime: %s", detail.c_str());
            Toast(L"FSR runtime: " + Widen(detail), true);
            return false;
        }
    }
    brp::media::AmdFsr::Variant variant = brp::media::AmdFsr::Variant::Auto;
    if (settings_.ai.sr_model == "fsr4") {
        variant = brp::media::AmdFsr::Variant::Fsr4;
    } else if (settings_.ai.sr_model == "fsr3") {
        variant = brp::media::AmdFsr::Variant::Fsr3;
    }
    ID3D11Device* sr_device =
        decode_device_ ? decode_device_
                       : (ActivePresenter() ? ActivePresenter()->device() : nullptr);
    ID3D11DeviceContext* sr_context =
        decode_context_ ? decode_context_
                        : (ActivePresenter() ? ActivePresenter()->context() : nullptr);
    if (!sr_device || !sr_context) {
        fsr_failed_ = true;
        Toast(L"FSR: no D3D11 device for the adapter", true);
        return false;
    }
    // FSR reinitialization replaces its shared output handle. Retire opened
    // DX12 wrappers first so a reused numeric handle cannot show an old frame.
    if (stream_dx12_) {
        stream_dx12_->ResetSharedCache();
    }
    std::string detail;
    if (!fsr_->Initialize(sr_device, sr_context, in_w, in_h, out_w, out_h, variant, false,
                          detail)) {
        fsr_failed_ = true;
        LogPrintf(LogLevel::Warning, "[next] FSR init %dx%d -> %dx%d: %s", in_w, in_h,
                  out_w, out_h, detail.c_str());
        Toast(L"FSR: " + Widen(detail), true);
        return false;
    }
    fsr_->SetSharpness(static_cast<float>(settings_.ai.fsr_sharpness) / 100.0f);
    fsr_ready_ = true;
    fsr_in_w_ = input_width;
    fsr_in_h_ = input_height;
    fsr_out_w_ = out_w;
    fsr_out_h_ = out_h;
    fsr_quality_ = quality;
    fsr_provider_ = fsr_->provider();
    return true;
}

bool NextApp::EnsureFsrFg(int width, int height) {
    if (!settings_.ai.frame_generation ||
        settings_.ai.fg_backend != AiBackend::FsrFg) {
        return false;
    }
    if (!settings_.ai.super_resolution ||
        !settings_.ai.SrWantsFsr(system_.gpu.nvidia)) {
        // FSR-G is defined as a companion to FSR SR. It never runs on DLSS SR.
        return false;
    }
    if (fsr_fg_failed_) {
        return false;
    }
    if (!system_.fsr_fg || !system_.fsr_sr || system_.fsr_dir.empty()) {
        fsr_fg_failed_ = true;
        Toast(L"FSR-G runtime missing", true);
        return false;
    }
    if (fsr_fg_dx12_ && fsr_fg_w_ == width && fsr_fg_h_ == height) {
        return true;
    }
    if (width <= 0 || height <= 0 || !fsr_ready_ || !fsr_) {
        return false;
    }
    StopFsrFg();
    fsr_fg_dx12_ = std::make_unique<brp::media::AmdFsrFg>();
    ID3D11Device* device =
        decode_device_ ? decode_device_
                       : (ActivePresenter() ? ActivePresenter()->device() : nullptr);
    std::string detail;
    if (!fsr_fg_dx12_->Start(device, system_.fsr_dir, width, height, detail)) {
        fsr_fg_dx12_.reset();
        fsr_fg_failed_ = true;
        LogPrintf(LogLevel::Warning, "[next] native FSR-G: %s", detail.c_str());
        Toast(L"FSR-G: " + Widen(detail), true);
        return false;
    }
    fsr_fg_w_ = width;
    fsr_fg_h_ = height;
    fsr_fg_reset_ = true;
    fg_dx12_w_ = width;
    fg_dx12_h_ = height;
    fg_pending_.clear();
    LogPrintf(LogLevel::Info, "[next] native FSR-G 2x at %dx%d", width, height);
    return true;
}

void NextApp::LogGpuMemoryDetail(const char* tag) {
    const std::uint64_t sr_bytes = dlss_sr_ ? dlss_sr_->resource_bytes() : 0;
    const std::uint64_t fg_bytes = dlss_fg_dx12_ ? dlss_fg_dx12_->resource_bytes() : 0;
    const int sr_live = (dlss_sr_ && dlss_sr_->ready()) ? 1 : 0;
    const int fg_live = (dlss_fg_dx12_ && dlss_fg_dx12_->available()) ? 1 : 0;
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    K32GetProcessMemoryInfo(::GetCurrentProcess(),
                            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                            sizeof(memory));
    LogPrintf(LogLevel::Info,
              "gpu-mem-detail: %s ngx-features %d sr-live %d fg-live %d "
              "veyla-owned %llu MB (sr %llu, fg %llu) process-private %llu MB "
              "working-set %llu MB",
              tag, brp::media::NgxLiveFeatureCount(), sr_live, fg_live,
              (sr_bytes + fg_bytes) / (1024ull * 1024ull),
              sr_bytes / (1024ull * 1024ull), fg_bytes / (1024ull * 1024ull),
              static_cast<unsigned long long>(memory.PrivateUsage) /
                  (1024ull * 1024ull),
              static_cast<unsigned long long>(memory.WorkingSetSize) /
                  (1024ull * 1024ull));
}

void NextApp::StopDlssFgDx12() {
    // The pending queue contains producer-owned shared handles. Retire it
    // before the generator closes those handles, and clear the surface cache
    // only after the wait so a recycled numeric HANDLE cannot alias the old
    // ID3D12Resource.
    fg_pending_.clear();
    fg_queued_new_ = false;
    output_due_ = -1.0;
    fg_dx12_reset_ = true;
    LogVideoMemory("fg-stop-enter", decode_device_);
    if (dlss_fg_dx12_) {
        dlss_fg_dx12_->Stop();
        dlss_fg_dx12_.reset();
    }
    fg_dx12_w_ = 0;
    fg_dx12_h_ = 0;
    LogVideoMemory("fg-stop-after-release", decode_device_);
    if (stream_dx12_) {
        stream_dx12_->ResetSharedCache();
    }
    // The worker still owns every output set that was queued or in flight.
    // Return those sets only after the presentation wait above; otherwise the
    // worker can overwrite a texture that the GPU is still reading. The
    // ledger makes this exactly-once across resets and stale/dropped frames.
    const std::vector<FgSetRef> released = worker_outputs_.ReleaseAll();
    ai_worker_have_output_ = false;
    ai_worker_output_ = {};
    ai_worker_output_ready_s_ = 0.0;
    if (!released.empty()) {
        LogPrintf(LogLevel::Info,
                  "[next] releasing %zu worker output set(s) during FG reset",
                  released.size());
        if (ai_worker_) {
            for (const FgSetRef& ref : released) {
                ai_worker_->Consume(ref.set, ref.kind);
            }
        }
    }
    LogGpuMemoryDetail("fg-stop-after-cache");
    LogVideoMemory("fg-stop-after-cache", decode_device_);
}

void NextApp::SuspendDlssFgDx12() {
    fg_pending_.clear();
    fg_queued_new_ = false;
    output_due_ = -1.0;
    fg_dx12_reset_ = true;
    fg_gate_blocks_ = 0;
    const bool keep_ngx = NgxReuseEnabled() && dlss_sr_ && dlss_sr_->ready();
    if (dlss_fg_dx12_) {
        // The feature, its D3D12 device/queue and its output ring stay alive.
        // When SR is retained too, its shared handles still name the same
        // textures, so keep the opened wrappers and the surface cache.
        dlss_fg_dx12_->SuspendSession(keep_ngx);
        LogPrintf(LogLevel::Info,
                  "[next] DLSS-G suspended for reconnect (feature retained, srh=%d)",
                  keep_ngx ? 1 : 0);
    }
    if (stream_dx12_ && !keep_ngx) {
        stream_dx12_->ResetSharedCache();
    }
    const std::vector<FgSetRef> released = worker_outputs_.ReleaseAll();
    ai_worker_have_output_ = false;
    ai_worker_output_ = {};
    ai_worker_output_ready_s_ = 0.0;
    if (!released.empty() && ai_worker_) {
        for (const FgSetRef& ref : released) {
            ai_worker_->Consume(ref.set, ref.kind);
        }
    }
    LogGpuMemoryDetail("fg-suspended");
}

void NextApp::StopFsrFg() {
    if (fsr_fg_dx12_) {
        fsr_fg_dx12_->Stop();
        fsr_fg_dx12_.reset();
    }
    fsr_fg_w_ = 0;
    fsr_fg_h_ = 0;
    fsr_fg_reset_ = true;
    // The queue holds shared handles owned by the generator. Never leave one
    // pointing into a destroyed context.
    fg_pending_.clear();
    fg_queued_new_ = false;
    output_due_ = -1.0;
    if (stream_dx12_) {
        stream_dx12_->ResetSharedCache();
    }
}

bool NextApp::EnsureDlssFg(int width, int height) {
    if (!settings_.ai.frame_generation ||
        settings_.ai.fg_backend != AiBackend::DlssFg) {
        return false;
    }
    if (settings_.ai.SrWantsFsr(system_.gpu.nvidia)) {
        return false;  // DLSS-G never pairs with FSR SR
    }
    if (dlss_fg_failed_) {
        return false;
    }
    const int requested = EffectiveFgMultiplier();
    // Forced multipliers: 3x-6x load the SM86 proxy below and use whatever the
    // user asked for. On an older card the worker may fail; that is the
    // documented trade-off, not silently stepped back to 2x.
    const int multiplier = requested;
    if (dlss_fg_ && dlss_fg_->ready() && dlss_fg_->width() == width &&
        dlss_fg_->height() == height) {
        if ((multiplier > 2) != dlss_fg_->proxy_runtime()) {
            // Crossing the 2x boundary changes which runtime is loaded:
            // official NVIDIA below it, SM86 proxy above it.
            StopDlssFg();
        } else {
            dlss_fg_->SetMultiplier(multiplier);
            return true;
        }
    }
    if (width <= 0 || height <= 0) {
        return false;
    }
    // The printable window is the worker's own presenter; anything larger is
    // refused instead of being silently scaled.
    if (width > 2560 || height > 1440) {
        return false;
    }
    if (dlss_fg_) {
        StopDlssFg();
    }
    if (!system_.dlss_fg || system_.dlssg_dir.empty()) {
        dlss_fg_failed_ = true;
        Toast(L"DLSS-G runtime missing: nvngx_dlssg.dll", true);
        return false;
    }
    dlss_fg_ = std::make_unique<DlssFg>();
    dlss_fg_->SetNeuralInWorker(NeuralInWorkerWanted());
    dlss_fg_->SetNeuralOptions(NeuralOptionsFrom(settings_.ai));
    std::string detail;
    if (!dlss_fg_->Start(system_.dlssg_dir, width, height, multiplier, detail)) {
        dlss_fg_.reset();
        dlss_fg_failed_ = true;
        Toast(L"DLSS-G: " + Widen(detail), true);
        return false;
    }
    fg_covering_ = false;
    fg_fps_ = 0.0;
    fg_actual_mult_ = 0;
    fg_dropped_ = 0;
    Toast(std::to_wstring(multiplier) + L"x DLSS-G active at " +
          std::to_wstring(width) + L"x" + std::to_wstring(height));
    return true;
}

void NextApp::StopDlssFg() {
    if (dlss_fg_) {
        dlss_fg_->Stop();
        dlss_fg_.reset();
    }
    fg_covering_ = false;
    fg_fps_ = 0.0;
    fg_actual_mult_ = 0;
}
void NextApp::ResetConnectionIntent() {
    watch_on_connect_ = false;
    connect_requested_ = false;
    reconnect_at_ = -1.0;
    reconnect_attempts_ = 0;
    disconnect_armed_ = false;
    // A new console selection is not an automatic reconnect target. The next
    // explicit Connect clears this flag again.
    user_disconnect_ = true;
}

void NextApp::SyncConsoleSettingsFromProfile() {
    if (!streaming_) {
        return;
    }
    ApplyConsoleMirror(settings_.console, streaming_->ConsoleMirror());
}

void NextApp::SelectConsole(const ConsoleCandidate& candidate) {
    if (!streaming_) {
        return;
    }
    const Status status = streaming_->SetConsole(candidate);
    if (!status.ok()) {
        Notify("Console selection failed: " + status.message(), "error",
               "pairing");
        return;
    }

    // StreamingService is authoritative. Mirror only the committed profile
    // into the UI settings; a failed settings save must not change the active
    // console or let an old manual override win.
    SyncConsoleSettingsFromProfile();
    settings_.console.manual_address = settings_.console.address;
    if (settings_.console.name.empty()) {
        settings_.console.name = candidate.name;
    }
    ResetConnectionIntent();
    if (!Apply()) {
        SyncConsoleSettingsFromProfile();
        Notify("Console selected, but settings could not be saved: " +
                   last_apply_error_,
               "error");
        return;
    }
    Notify("Console selected", "success");
}

void NextApp::ApplyManualConsoleAddress(const std::string& address) {
    if (!streaming_) {
        return;
    }
    const Status status = streaming_->SetManualHost(address);
    if (!status.ok()) {
        Notify("Manual address failed: " + status.message(), "error");
        return;
    }
    SyncConsoleSettingsFromProfile();
    settings_.console.manual_address = settings_.console.address;
    ResetConnectionIntent();
    if (!Apply()) {
        SyncConsoleSettingsFromProfile();
        Notify("Manual address applied, but settings could not be saved: " +
                   last_apply_error_,
               "error");
        return;
    }
    Notify("Manual console address applied", "success");
}

void NextApp::ClearManualConsoleAddress() {
    if (!streaming_) {
        return;
    }
    const Status status = streaming_->ClearManualHost();
    if (!status.ok()) {
        Notify("Manual address clear failed: " + status.message(), "error");
        return;
    }
    SyncConsoleSettingsFromProfile();
    settings_.console.manual_address = settings_.console.address;
    ResetConnectionIntent();
    if (!Apply()) {
        SyncConsoleSettingsFromProfile();
        Notify("Using the discovered address, but settings could not be saved: " +
                   last_apply_error_,
               "error");
        return;
    }
    Notify("Using the discovered console address", "success");
}

void NextApp::ConnectStream() {
    if (!streaming_) {
        return;
    }
    // A new attempt owns a new failure sequence.
    handled_failure_seq_ = 0;
    // Every Remote Play session gets a fresh AI worker. A worker from a prior
    // attempt must never be reused, and an idle worker after a failed connect
    // must not survive into the next session.
    StopAiWorker();
    ai_worker_failed_ = false;
    // A new session creates a new decoder texture ring and therefore new NT
    // handles. Retire the old surface wrappers/fences before numeric handle
    // reuse can alias them.
    if (stream_dx12_) {
        stream_dx12_->ResetSharedCache();
    }
    streaming_->SetBufferFloor(settings_.streaming.frame_buffer);
    // Rebaseline Phase 1.3 diagnostics for this session. The presenter and
    // generator are recreated lazily; resetting here keeps a reconnect from
    // blending two workloads in one histogram.
    if (stream_dx12_) {
        stream_dx12_->ResetDiag();
    }
    if (dlss_fg_dx12_) {
        dlss_fg_dx12_->ResetDiag();
    }
    stream_frame_wait_.Reset();
    fg_due_wait_.Reset();
    fg_process_diag_.Reset();
    fg_pair_late_.Reset();
    loop_wait_.Reset();
    nr_process_.Reset();
    prep_.Reset();
    source_interval_diag_.Reset();
    fg_gate_wait_.Reset();
    nr_last_ms_ = 0.0;
    prep_last_ms_ = 0.0;
    fg_pair_seq_ = 0;
    fg_pairs_submitted_ = 0;
    fg_pairs_completed_ = 0;
    fg_pairs_aborted_ = 0;
    fg_generated_drops_ = 0;
    fg_real_drops_ = 0;
    last_fg_unique_decoded_ms_ = -1.0;
    last_fg_unique_interval_ms_ = 0.0;
    last_fg_interval_ms_ = 0.0;
    last_fg_content_fps_ = 0.0;
    fg_burst_rate_.Reset();
    queue_diag_head_ = 0;
    queue_diag_total_ = 0;
    queue_diag_seen_ = 0;
    queue_diag_fresh_total_ = 0;
    queue_diag_fresh_seen_ = 0;
    queue_diag_peak_ = 0;
    have_fresh_diag_ = false;
    last_pull_qpc_ms_ = 0.0;
    last_pull_gap_ms_ = 0.0;
    last_loop_wait_ms_ = 0.0;
    last_fg_due_wait_ms_ = 0.0;
    fg_queue_max_ = 0;
    fg_deadline_misses_ = 0;
    fg_gate_blocks_ = 0;
    fg_pairs_dropped_ = 0;
    disconnect_armed_ = false;
    content_fps_ = 0.0;
    content_unique_ = 0;
    content_window_ = -1.0;
    motion_prev_.clear();
    motion_w_ = 0;
    motion_h_ = 0;
    {
        // Wi-Fi is a development diagnostic: do not even query it in production.
        if (CurrentLogLevel() <= LogLevel::Debug) {
            const WifiInfo wifi = ProbeWifi();
            {
                std::lock_guard<std::mutex> lock(wifi_mutex_);
                wifi_ = wifi;
            }
            LogInfo(FormatWifi(wifi));
        }
        const std::string fg =
            settings_.ai.frame_generation
                ? std::string(ToString(settings_.ai.fg_backend))
                : std::string("off");
        LogPrintf(
            LogLevel::Info,
            "session: fps=%d buffer=%d bitrate=%d decoder=%s vsync=%s "
            "poll=%dHz sr=%s fg=%s refresh=%dHz sr_out=%d sr_q=%d "
            "sr_preset=%d fsr_q=%d fsr_sharp=%d fg_mult=%d neural=%d "
            "audio=%s audio_ms=%d pad=%d monitor=%d color=%s sharp=%d "
            "reflex=%d render=%d",
            settings_.streaming.fps, settings_.streaming.frame_buffer,
            settings_.streaming.bitrate_kbps, settings_.streaming.decoder.c_str(),
            PresentVsync() ? "on" : "off", settings_.controller.poll_hz,
            settings_.ai.super_resolution ? settings_.ai.sr_model.c_str() : "off",
            fg.c_str(), RefreshHz(), static_cast<int>(settings_.ai.sr_output),
            settings_.ai.sr_quality, settings_.ai.sr_preset,
            settings_.ai.fsr_quality, settings_.ai.fsr_sharpness,
            settings_.ai.fg_multiplier, settings_.ai.neural_render ? 1 : 0,
            settings_.audio.device.c_str(), settings_.audio.buffer_ms,
            settings_.controller.enabled ? 1 : 0, settings_.display.monitor,
            settings_.video.color_space.c_str(), settings_.video.sharpening,
            settings_.video.reflex, settings_.video.render_target);
    }
    ConsoleSettings console = settings_.console;
    console.fps = settings_.streaming.fps;
    // StreamingService owns the selected console and the explicit manual-host
    // choice. ConsoleSettings.address is only a settings mirror.
    OpenAudio();
    streaming_->SetAudio(audio_.is_open() ? &audio_ : nullptr);
    streaming_->SetStreamSettings(settings_.streaming);
    streaming_->SetCpuPixels(NeedsCpuPixels());
    const Status status = streaming_->Connect(console);
    if (status.ok()) {
        stream_restart_pending_ = false;
        watch_on_connect_ = true;
        user_disconnect_ = false;
        connect_requested_ = true;
        reconnect_at_ = -1.0;
        Notify("Connecting to " + streaming_->ActiveHost(), "info");
        {
            // Overlap the ~6 s AI worker initialization with the console
            // handshake instead of freezing the first seconds of video.
            int ai_input_w = 1920;
            int ai_input_h = 1080;
            switch (settings_.streaming.input) {
                case Resolution::R1440:
                    ai_input_w = 2560;
                    ai_input_h = 1440;
                    break;
                case Resolution::R2160:
                    ai_input_w = 3840;
                    ai_input_h = 2160;
                    break;
                default:
                    break;
            }
            StartAiWorker(ai_input_w, ai_input_h);
            now_ = SecondsNow();
        }
    } else {
        const std::string detail = status.message();
        const bool needs_pairing =
            detail.find("not paired") != std::string::npos ||
            detail.find("PIN") != std::string::npos ||
            detail.find("no console saved") != std::string::npos ||
            detail.find("address") != std::string::npos;
        Notify(detail, "error", needs_pairing ? "pairing" : "");
    }
}

void NextApp::CleanupFailedStream() {
    // StreamingService has already stopped the decoder/transport. This routine
    // owns the shell-side session resources so a retry starts from a clean
    // audio/AI/surface state without pretending the user disconnected.
    if (watching_) {
        ToggleWatch(false);
    }
    StopAiWorker();
    fg_pending_.clear();
    worker_outputs_.Clear();
    fg_queued_new_ = false;
    output_due_ = -1.0;
    if (stream_dx12_) {
        stream_dx12_->ResetSharedCache();
    }
    if (streaming_) {
        streaming_->SetAudio(nullptr);
    }
    audio_.Close();
    have_frame_ = false;
    video_frame_ = media::DecodedFrame{};
    source_frame_w_ = 0;
    source_frame_h_ = 0;
    watch_on_connect_ = false;
    reconnect_at_ = -1.0;
    stream_restart_pending_ = false;
    LogPrintf(LogLevel::Info,
              "[next] failed-session cleanup complete; auto-reconnect remains armed");
}

void NextApp::DisconnectStream() {
    disconnect_armed_ = false;
    handled_failure_seq_ = 0;
    if (!streaming_) {
        return;
    }
    if (watching_) {
        ToggleWatch(false);
    }
    streaming_->Disconnect();
    StopAiWorker();
    LogVideoMemory("decoder-closed", decode_device_);
    // Reuse keeps the SR feature alive across reconnects; only the hard-stop
    // path releases it before trimming. A retained feature must not be evicted
    // by the process-wide DXGI trim while it is still referenced.
    const bool reuse_ngx = NgxReuseEnabled() && stream_dx12_ && dlss_sr_ &&
                           dlss_sr_->ready();
    if (dlss_fg_dx12_ && NgxReuseEnabled()) {
        dlss_fg_dx12_->SuspendSession(reuse_ngx);
    }
    if (dlss_sr_ && !reuse_ngx) {
        dlss_sr_->Shutdown();
        dlss_ready_ = false;
        dlss_in_w_ = 0;
        dlss_in_h_ = 0;
    }
    TrimVideoMemory(decode_device_);
    LogGpuMemoryDetail("disconnect");
    LogVideoMemory("trimmed", decode_device_);
    streaming_->SetAudio(nullptr);
    audio_.Close();
    watch_on_connect_ = false;
    user_disconnect_ = true;
    connect_requested_ = false;
    reconnect_attempts_ = 0;
    stream_restart_pending_ = false;
    esc_at_ = -1.0;
    Toast(L"Disconnected");
}

void NextApp::HandleBridgeCommand(const std::string& command) {
    if (command.rfind("pad_test ", 0) == 0 &&
        std::getenv("VEYLA_DEV_PAD") != nullptr) {
        // Development harness: pad_test <rx> <ry> <seconds> <button-mask>
        float rx = 0.0f;
        float ry = 0.0f;
        double seconds = 0.0;
        unsigned buttons = 0;
        if (std::sscanf(command.c_str() + 9, "%f %f %lf %u", &rx, &ry, &seconds,
                        &buttons) >= 3) {
            SetPadOverride(std::clamp(rx, -1.0f, 1.0f),
                           std::clamp(ry, -1.0f, 1.0f), buttons, seconds);
            LogPrintf(LogLevel::Info,
                      "dev pad: rx=%.2f ry=%.2f buttons=0x%X for %.1f s", rx, ry,
                      buttons, seconds);
        }
    } else if (command == "pad_release" &&
               std::getenv("VEYLA_DEV_PAD") != nullptr) {
        SetPadOverride(0.0f, 0.0f, 0u, 0.0);
    } else if (command.rfind("capture_seq ", 0) == 0 &&
               std::getenv("VEYLA_DEV_PAD") != nullptr) {
        capture_seq_remaining_ = std::max(0, std::atoi(command.c_str() + 12));
        capture_seq_index_ = 0;
    } else if (command.rfind("fg_capture ", 0) == 0 &&
               std::getenv("VEYLA_DEV_PAD") != nullptr && dlss_fg_dx12_) {
        // Dev harness: sample the generator's own real/generated textures.
        const int frames = std::max(0, std::atoi(command.c_str() + 11));
        std::error_code ec;
        const std::filesystem::path dir =
            std::filesystem::temp_directory_path(ec) / "veyla-capture" / "fgcap";
        if (!ec) {
            dlss_fg_dx12_->StartCapture(frames, dir.string());
            LogPrintf(LogLevel::Info, "dev fg capture: %d frames -> %s", frames,
                      dir.string().c_str());
        }
    } else if (command == "connect") {
        if (!streaming_ || !streaming_->Connected()) {
            ConnectStream();
        }
    } else if (command == "watch") {
        if (streaming_ && streaming_->Connected() && !watching_) {
            ToggleWatch(true);
        }
    } else if (command == "stop_watch") {
        if (watching_) {
            ToggleWatch(false);
        }
    } else if (command == "disconnect") {
        DisconnectStream();
    } else if (command == "apply") {
        ReloadSettingsFromDisk();
    } else if (command == "check-update") {
        // The repository can be blank in an old settings file; that used to
        // make the check fail with a confusing message. Fall back to the
        // shipped default instead.
        ReloadSettingsFromDisk();
        std::string repo = settings_.general.update_repo;
        if (repo.empty()) {
            repo = "bulinatu/Veyla";
        }
        update_.Check(repo, settings_.general.update_channel == 1, AppVersion());
    } else if (command == "download-update") {
        update_.Download();
    } else if (command == "install-update") {
        if (UpdateInstallBlockedByActiveStream(
                streaming_ != nullptr, watching_,
                streaming_ && streaming_->Connected())) {
            Notify("Disconnect before installing an update. Veyla will not close an active stream.",
                   "error");
        } else {
            std::string update_error;
            if (update_.Install(std::filesystem::path(system_.exe_dir),
                                ::GetCurrentProcessId(), update_error)) {
                // Tell the shell that the installer really started; only then
                // may it quit and let the setup replace the executables.
                bridge_.Publish("E update-launched");
            } else {
                Toast(L"Update: " + Widen(update_error), true);
            }
        }
    } else if (command == "devices") {
        publish_devices_ = true;
    } else if (command == "discover") {
        if (streaming_) {
            const Status status = streaming_->StartDiscovery();
            if (!status.ok()) {
                Notify("Discovery failed: " + status.message(), "error");
            }
        }
    } else if (command.rfind("console_use ", 0) == 0) {
        const std::string address = command.substr(12);
        bool found = false;
        if (streaming_) {
            for (const auto& candidate : streaming_->Discovered()) {
                if (candidate.address == address) {
                    found = true;
                    SelectConsole(candidate);
                    break;
                }
            }
        }
        if (!found) {
            Notify("Console is no longer available. Discover again.", "error",
                   "pairing");
        }
    } else if (command.rfind("console_manual ", 0) == 0) {
        ApplyManualConsoleAddress(command.substr(15));
    } else if (command == "console_manual_clear") {
        ClearManualConsoleAddress();
    } else if (command.rfind("pair ", 0) == 0) {
        if (streaming_) {
            const unsigned long pin = std::strtoul(command.c_str() + 5, nullptr, 10);
            if (pin < 10000000ul || pin > 99999999ul) {
                Notify("The PIN must be 8 digits", "error", "pairing");
            } else {
                const Status status = streaming_->Pair(static_cast<std::uint32_t>(pin));
                if (!status.ok() &&
                    status.message() == "the PIN must be 8 digits") {
                    Notify(status.message(), "error", "pairing");
                } else if (!status.ok()) {
                    // Pair() publishes the exact failure through pairing_message.
                    Toast(Widen(status.message()), true);
                } else {
                    Toast(L"Pairing...");
                }
            }
        }
    } else if (command == "psn-open") {
        if (streaming_) {
            std::string detail;
            const Status status = streaming_->OpenPsnLogin(detail);
            if (status.ok() && !detail.empty()) {
                bridge_.Publish("E {\"kind\":\"psn_url\",\"url\":\"" + JsonEscape(detail) +
                                "\"}");
            } else {
                Toast(status.ok() ? std::wstring(L"PSN login unavailable")
                                  : Widen(status.message()),
                      true);
            }
        }
    } else if (command.rfind("psn-complete ", 0) == 0) {
        if (streaming_) {
            std::string detail;
            const Status status = streaming_->CompletePsnLogin(command.substr(13), detail);
            Toast(status.ok() ? std::wstring(L"PSN account linked") : Widen(detail),
                  !status.ok());
        }
    } else if (command == "profiles") {
        publish_profiles_ = true;
    } else if (command.rfind("profile_apply ", 0) == 0) {
        ApplyProfileById(command.substr(14));
    } else if (command == "profile_save") {
        SaveProfileByName({});
    } else if (command.rfind("profile_save ", 0) == 0) {
        SaveProfileByName(command.substr(13));
    } else if (command.rfind("profile_delete ", 0) == 0) {
        DeleteProfileById(command.substr(15));
    } else if (command == "overlay_open") {
        overlay_pause_fg_ = true;
        if (dlss_fg_) {
            dlss_fg_->Hide();
        }
        if (overlay_.visible()) {
            overlay_.Hide();
        }
    } else if (command == "overlay_close") {
        overlay_pause_fg_ = false;
    } else if (command == "leave_watch") {
        if (watching_) {
            ToggleWatch(false);
        }
    } else if (command == "disconnect_now") {
        DisconnectStream();
    } else if (command == "shutdown") {
        if (window_) {
            ::PostMessageW(window_->hwnd(), WM_CLOSE, 0, 0);
        }
    } else if (command == "fullscreen") {
        ToggleBorderlessFullscreen();
    } else if (command == "ping") {
        if (window_) {
            bridge_.Publish(std::string("S {\"state\":\"pong\"}"));
        }
    }
}

void NextApp::ReloadSettingsFromDisk() {
    if (!host_->Config()) {
        Notify("Settings store is unavailable", "error");
        return;
    }
    AppSettings fresh;
    std::vector<std::string> warnings;
    const Status loaded = host_->Config()->Load(fresh, warnings);
    if (!loaded.ok()) {
        Notify("Settings reload failed: " + loaded.message(), "error");
        return;
    }
    // Console identity and the manual host are owned by StreamingService.
    // A settings-file write can only update the candidate address. The active
    // mirror always comes from the committed profile, so a stale shell write
    // cannot display or select an old console.
    if (streaming_) {
        ApplyConsoleMirror(fresh.console, streaming_->ConsoleMirror());
    }
    settings_ = fresh;
    if (!Apply()) {
        SyncConsoleSettingsFromProfile();
        Notify("Settings apply failed: " + last_apply_error_, "error");
    }
}

void NextApp::PublishBridgeStatus() {
    if (++link_ticks_ >= 40) {
        link_ticks_ = 0;
        const std::string link = NetworkLinkName();
        if (link != link_type_) {
            link_type_ = link;
            LogPrintf(LogLevel::Info, "[net] default route link=%s",
                      link_type_.c_str());
        }
    }
    const StreamSnapshot stream = streaming_ ? streaming_->Snapshot() : StreamSnapshot{};
    if (stream.source_fps > 10.0) {
        stream_source_fps_ = stream.source_fps;
    }
    if (stream.source_unique_fps > 10.0) {
        stream_unique_fps_ = stream.source_unique_fps;
    }
    UpdateAutoFgMultiplier();
    UpdateAdaptiveFgMultiplier();
    const bool streaming_now = watching_ && stream.connected;
    // The shell side of the story: what the user actually sees. Every ~5 s at
    // Debug so a stutter can be tied to network loss, decoder time or
    // presentation refresh holds instead of guesswork.
    if (CurrentLogLevel() <= LogLevel::Debug && ++stats_ticks_ >= 50) {
        stats_ticks_ = 0;
        char line[960] = {};
        char present_lost_text[24] = {};
        if (stream_dx12_) {
            std::snprintf(present_lost_text, sizeof(present_lost_text), "%llu",
                          present_lost_);
        } else {
            std::snprintf(present_lost_text, sizeof(present_lost_text), "n/a (D3D11)");
        }
        const brp::PadState pad = pad_.snapshot();
        std::snprintf(
            line, sizeof(line),
            "present: state=%s connected=%d, source %.1f fps, shown %d fps, "
            "loss %.2f%%, drops %d encdrops %d idr %d, decode %.1f/%.1f ms, "
            "age %.1f (p50 %.1f p95 %.1f p99 %.1f) ms, cadence %.1f/%.1f/%.1f ms, "
            "present_lost %s, refresh_holds %llu/s, link=%s, input %.1f/%.1f ms, "
            "ping=%dms, audio=%d under=%d lat=%.1fms peak=%.2f, "
            "pad=%d %s bt=%d batt=%d headset=%d",
            stream.state.c_str(), stream.connected ? 1 : 0, stream.source_fps,
            display_rate_, stream.loss_percent, stream.decoder_drops,
            stream.encoded_drops, stream.idr_requests, stream.decode_ms,
            stream.decode_ms_max, last_age_ms_,
            frame_age_.Percentile(0.50), frame_age_.Percentile(0.95),
            frame_age_.Percentile(0.99), cadence_p50_,
            video_intervals_.Percentile(0.95), cadence_p99_, present_lost_text,
            refresh_holds_rate_, link_type_.empty() ? "unknown" : link_type_.c_str(),
            streaming_ ? streaming_->InputResponseMs() : 0.0,
            streaming_ ? streaming_->InputResponseAvgMs() : 0.0,
            ping_ms_.load(), audio_.is_open() ? 1 : 0, audio_.underruns(),
            audio_.latency_ms(), static_cast<double>(audio_.peak()),
            pad.connected ? 1 : 0,
            pad.connected ? pad.name.c_str() : "none", pad.bluetooth ? 1 : 0,
            pad.battery_percent, pad.headset ? 1 : 0);
        LogDebug(line);
    }
    // Phase 2.0 CPU ownership evidence: total live frames/bytes include pool
    // hits and allocation fallbacks, not just the free-list cache.
    if (CurrentLogLevel() <= LogLevel::Debug && ++cpu_stats_ticks_ >= 10) {
        cpu_stats_ticks_ = 0;
        if (streaming_) {
            const media::CpuFramePoolStats cpu = streaming_->CpuPoolStats();
            LogPrintf(
                LogLevel::Info,
                "cpu-pool: live %llu frames %llu bytes (peak %llu/%llu), "
                "retained %llu bytes in %llu buffers, hits %llu misses %llu "
                "fallbacks %llu async %llu (peak %llu), post-shutdown %llu, "
                "queue %d",
                static_cast<unsigned long long>(cpu.outstanding),
                static_cast<unsigned long long>(cpu.outstanding_bytes),
                static_cast<unsigned long long>(cpu.peak_outstanding),
                static_cast<unsigned long long>(cpu.peak_outstanding_bytes),
                static_cast<unsigned long long>(cpu.retained_bytes),
                static_cast<unsigned long long>(cpu.free_buffers),
                static_cast<unsigned long long>(cpu.hits),
                static_cast<unsigned long long>(cpu.misses),
                static_cast<unsigned long long>(cpu.fallbacks),
                static_cast<unsigned long long>(cpu.async_frames),
                static_cast<unsigned long long>(cpu.peak_async_frames),
                static_cast<unsigned long long>(cpu.post_shutdown_returns),
                streaming_ ? streaming_->QueueDepth() : 0);
        }
    }
    if (!watching_ && ++gpu_mem_ticks_ >= 50) {
        gpu_mem_ticks_ = 0;
        LogVideoMemory("idle", decode_device_);
    }
    if (++latency_ticks_ >= 50) {
        latency_ticks_ = 0;
        if (watching_ && streaming_ && streaming_->Connected()) {
            const double input_ms = streaming_->InputResponseMs();
            const double input_avg = streaming_->InputResponseAvgMs();
            // DXGI frame statistics can report a negative present-to-scanout
            // value when the QPC sample lands before the reported vblank. Never
            // publish that as negative user-facing latency.
            const double present_lag = std::max(
                0.0, stream_dx12_
                         ? stream_dx12_->present_lag_ms()
                         : (ActivePresenter() ? ActivePresenter()->present_lag_ms()
                                              : 0.0));
            LogPrintf(LogLevel::Info,
                      "latency: input %.1f/%.1f ms, age %.1f ms, present %.1f ms, "
                      "buffer %d, fg_queue %zu, vsync %d",
                      input_ms, input_avg, last_age_ms_, present_lag,
                      settings_.streaming.frame_buffer, fg_pending_.size(),
                      PresentVsync() ? 1 : 0);
        }
    }
    std::string json;
    json.reserve(512);
    json += "S {";
    auto text = [&json](const char* key, const std::string& value, bool comma) {
        json += '"';
        json += key;
        json += "\":\"";
        for (const char ch : value) {
            if (ch == '"' || ch == '\\') {
                json += '\\';
                json += ch;
            } else if (ch == '\n') {
                // Release notes are multi-line: keep the line breaks so the
                // shell can lay them out instead of showing one long run.
                json += "\\n";
            } else if (ch == '\r') {
                continue;
            } else if (ch == '\t') {
                json += "\\t";
            } else if (static_cast<unsigned char>(ch) >= 0x20) {
                json += ch;
            } else {
                json += ' ';
            }
        }
        json += '"';
        if (comma) {
            json += ',';
        }
    };
    auto number = [&json](const char* key, double value, bool comma) {
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "%s\":%.3f", key, value);
        json += '"';
        json += buffer;
        if (comma) {
            json += ',';
        }
    };
    auto integer = [&json](const char* key, long long value, bool comma) {
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "%s\":%lld", key, value);
        json += '"';
        json += buffer;
        if (comma) {
            json += ',';
        }
    };
    auto flag = [&json](const char* key, bool value, bool comma) {
        json += '"';
        json += key;
        json += value ? "\":true" : "\":false";
        if (comma) {
            json += ',';
        }
    };

    text("engine_version", AppVersion(), true);
    text("state", stream.state.empty() ? "idle" : stream.state, true);
    flag("connected", stream.connected, true);
    flag("streaming", streaming_now, true);
    flag("connecting", stream.connecting, true);
    flag("armed", disconnect_armed_, true);
    flag("has_credentials", stream.has_credentials, true);
    flag("discovering", stream.discovering, true);
    flag("pairing", stream.pairing, true);
    text("pairing_message", stream.pairing_message, true);
    integer("pairing_seq", static_cast<long long>(stream.pairing_seq), true);
    text("pairing_kind", stream.pairing_kind, true);
    number("pairing_age_ms", stream.pairing_age_ms, true);
    text("psn_id", streaming_ ? streaming_->Profile().psn_numeric_id : std::string(), true);
    text("message", stream.message, true);
    integer("message_seq", static_cast<long long>(stream.message_seq), true);
    text("message_kind", stream.message_kind, true);
    number("message_age_ms", stream.message_age_ms, true);
    flag("retry_eligible", stream.retry_eligible, true);
    flag("auto_retry", stream.auto_retry, true);
    text("failure", stream.failure, true);
    text("retry_hint", stream.retry_hint, true);
    integer("notice_seq", static_cast<long long>(notice_seq_), true);
    text("notice_kind", notice_kind_, true);
    text("notice_text", notice_text_, true);
    text("notice_action", notice_action_, true);
    const double notice_age_ms =
        notice_seq_ == 0
            ? 0.0
            : std::max(0.0, std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - notice_at_)
                                  .count());
    number("notice_age_ms", notice_age_ms, true);
    const std::string console_name =
        streaming_ && !streaming_->Profile().name.empty() ? streaming_->Profile().name
                                                          : settings_.console.name;
    text("console_name", console_name, true);
    const std::string console_address =
        streaming_ ? streaming_->ActiveHost() : settings_.console.address;
    text("console_address", console_address, true);
    text("codec", stream.codec, true);
    {
        const UpdateStatus update = update_.Snapshot();
        text("update_state", UpdateStateName(update.phase), true);
        text("update_version", update.version, true);
        text("update_notes", update.notes, true);
        text("update_url", update.page_url, true);
        text("update_error", update.error, true);
        text("update_asset", update.asset_path, true);
        number("update_progress", update.progress, true);
        if (update.phase != last_update_phase_) {
            last_update_phase_ = update.phase;
            LogPrintf(LogLevel::Info, "[update] %s version=%s error=%s",
                      UpdateStateName(update.phase).c_str(), update.version.c_str(),
                      update.error.c_str());
        }
    }
    integer("width", stream.source_width, true);
    integer("height", stream.source_height, true);
    number("fps", stream.source_fps, true);
    number("content_fps", content_fps_, true);
    number("bitrate", stream.bitrate_kbps, true);
    number("loss", stream.loss_percent, true);
    number("jitter", stream.jitter_ms, true);
    number("decode_ms", stream.decode_ms, true);
    number("decode_max", stream.decode_ms_max, true);
    number("loop_p99", loop_p99_, true);
    integer("drops", stream.decoder_drops, true);
    integer("q3_events", stream.queue3_events, true);
    integer("q3_fresh", stream.queue3_fresh_drops, true);
    integer("q3_stale", stream.queue3_stale_drops, true);
    integer("q3_dup", stream.queue3_duplicate_drops, true);
    integer("q_peak", stream.queue_pressure_peak, true);
    integer("uniq_recv",
            streaming_ ? static_cast<long long>(streaming_->UniqueReceived()) : 0,
            true);
    integer("uniq_sub",
            streaming_ ? static_cast<long long>(streaming_->UniqueSubmitted()) : 0,
            true);
    integer("uniq_rej",
            streaming_ ? static_cast<long long>(streaming_->UniqueDrops()) : 0,
            true);
    integer("uniq_discarded",
            streaming_ ? static_cast<long long>(streaming_->UniqueDiscarded()) : 0,
            true);
    integer("dup_removed",
            streaming_ ? static_cast<long long>(streaming_->DuplicateDrops()) : 0,
            true);
    integer("fg_pairs_submitted", fg_pairs_submitted_, true);
    integer("fg_pairs_completed", fg_pairs_completed_, true);
    integer("fg_pairs_aborted", fg_pairs_aborted_, true);
    integer("fg_generated_drops", fg_generated_drops_, true);
    integer("fg_real_drops", fg_real_drops_, true);
    if (stream_dx12_) {
        const auto& fd = stream_dx12_->diag();
        number("gpu_wait_p95", fd.wait_gpu.Percentile(0.95), true);
        number("gpu_wait_max", fd.wait_gpu.Max(), true);
        number("fence_p95", fd.fence_wait.Percentile(0.95), true);
        number("present_p95", fd.present.Percentile(0.95), true);
        number("present_max", fd.present.Max(), true);
        number("submit_mean_ms",
               fd.list_close.Mean() + fd.execute.Mean() + fd.signal.Mean(), true);
        number("fg_due_p95", fg_due_wait_.Percentile(0.95), true);
        number("fg_pair_late_p95", fg_pair_late_.Percentile(0.95), true);
        integer("fg_queue", static_cast<long long>(fg_pending_.size()), true);
    }
    integer("fec_failures", stream.fec_failures, true);
    integer("chiaki_idr_recoveries", stream.chiaki_idr_recoveries, true);
    integer("recovered_frames", stream.recovered_frames, true);
    number("cadence_p50", cadence_p50_, true);
    number("cadence_p99", cadence_p99_, true);
    number("scanout_hz", present_refresh_hz_, true);
    number("refresh_holds_per_s", static_cast<double>(refresh_holds_rate_), true);
    integer("present_lost", static_cast<long long>(present_lost_), true);
    // Only the DX12 stream surface counts Present losses; the D3D11 fallback
    // does not expose a return value, so a zero there is not proof of success.
    flag("present_lost_valid", stream_dx12_ != nullptr, true);
    number("shown_fps", static_cast<double>(display_rate_), true);
    number("age_ms", last_age_ms_, true);
    number("present_lag_ms",
           std::max(0.0, stream_dx12_
                             ? stream_dx12_->present_lag_ms()
                             : (ActivePresenter() ? ActivePresenter()->present_lag_ms()
                                                  : 0.0)),
           true);
    number("input_ms", streaming_ ? streaming_->InputResponseMs() : 0.0, true);
    number("input_avg_ms",
           streaming_ ? streaming_->InputResponseAvgMs() : 0.0, true);
    flag("restart_pending", stream_restart_pending_, true);
    const bool fsr_sr_active = settings_.ai.SrWantsFsr(system_.gpu.nvidia);
    const bool worker_status = ai_worker_active_ && ai_worker_;
    const brp::media::AiWorkerClient::Status worker =
        worker_status ? ai_worker_->status()
                      : brp::media::AiWorkerClient::Status{};
    number("sr_ms",
           worker_status && worker.sr_active
               ? static_cast<double>(ai_worker_output_.sr_ms)
               : (fsr_sr_active ? (fsr_ ? fsr_->last_ms() : 0.0)
                                : (dlss_sr_ ? dlss_sr_->last_ms() : 0.0)),
           true);
    number("fg_ms",
           worker_status && worker.dlssg_active
               ? static_cast<double>(ai_worker_output_.fg_ms)
               : (fsr_fg_dx12_ ? fsr_fg_dx12_->last_ms()
                               : (dlss_fg_dx12_ ? dlss_fg_dx12_->last_ms()
                                                : (dlss_fg_ ? dlss_fg_->process_ms()
                                                            : 0.0))),
           true);
    const int fg_generated_value =
        worker_status && worker.dlssg_active
            ? (worker.generated > 0
                   ? worker.generated
                   : (ai_worker_output_.generated > 0
                          ? ai_worker_output_.generated
                          : std::max(1, worker.effective_multiplier - 1)))
            : (fsr_fg_dx12_ ? fsr_fg_dx12_->actual_generated()
                            : (dlss_fg_dx12_ ? dlss_fg_dx12_->actual_generated()
                                             : (dlss_fg_ ? dlss_fg_->actual_multiplier() - 1
                                                         : 0)));
    integer("generated", fg_generated_value, true);
    flag("dlss_fg_ready", system_.dlss_fg, true);
    flag("dlss_fg_multi", system_.dlss_fg_multi, true);
    flag("dlss_sr_ready", system_.dlss_sr, true);
    flag("fsr_sr_ready", system_.fsr_sr, true);
    flag("fsr_fg_ready", system_.fsr_fg, true);
    flag("dx12_surface", stream_dx12_ != nullptr, true);
    text("sr_backend", settings_.ai.sr_model, true);
    text("fg_backend", std::string(ToString(settings_.ai.fg_backend)), true);
    text("sr_provider",
         fsr_sr_active
             ? (fsr_provider_.empty() ? "FSR" : fsr_provider_)
             : (dlss_ready_ ? "DLSS" : ""),
         true);
    text("fsr_provider", fsr_provider_, true);
    const bool effective_worker_status = ai_worker_active_ && ai_worker_;
    const brp::media::AiWorkerClient::Status effective_worker =
        effective_worker_status ? ai_worker_->status()
                                : brp::media::AiWorkerClient::Status{};
    const int fg_requested = effective_worker_status
                                 ? effective_worker.requested_multiplier
                                 : EffectiveFgMultiplier();
    const int fg_effective =
        effective_worker_status && effective_worker.dlssg_active
            ? effective_worker.effective_multiplier
            : (fsr_fg_dx12_ ? 2
                            : (dlss_fg_dx12_ ? dlss_fg_dx12_->effective_multiplier()
                                             : (dlss_fg_ ? dlss_fg_->actual_multiplier()
                                                         : 1)));
    const int fg_max =
        effective_worker_status && effective_worker.dlssg_active
            ? effective_worker.max_multiplier
            : (system_.dlss_fg_multi ? 6 : 2);
    integer("fg_requested_multiplier", fg_requested, true);
    integer("fg_effective_multiplier", fg_effective, true);
    integer("fg_max_multiplier", fg_max, true);
    flag("worker_ready",
         effective_worker_status && effective_worker.worker_ready, true);
    flag("sr_active",
         effective_worker_status ? effective_worker.sr_active : dlss_ready_, true);
    flag("dlaa_active",
         effective_worker_status
             ? effective_worker.dlaa_active
             : (dlss_ready_ && settings_.ai.sr_quality >= 5),
         true);
    flag("dlssg_active",
         effective_worker_status ? effective_worker.dlssg_active
                                 : (dlss_fg_dx12_ != nullptr),
         true);
    flag("mfg_active",
         effective_worker_status ? effective_worker.mfg_active : false, true);
    flag("proxy_supported", system_.proxy_supported, true);
    flag("proxy_present",
         effective_worker_status ? effective_worker.proxy_present
                                 : system_.proxy_present,
         true);
    flag("proxy_mapped",
         effective_worker_status ? effective_worker.proxy_mapped
                                 : brp::media::DlssgProxyLoaded(),
         true);
    flag("proxy_ready",
         effective_worker_status ? effective_worker.proxy_ready
                                 : brp::media::DlssgProxyReady(),
         true);
    text("proxy_error",
         effective_worker_status && effective_worker.proxy_error
             ? effective_worker.detail
             : (system_.proxy_error.empty() ? std::string() : system_.proxy_error),
         true);
    flag("fallback_active",
         effective_worker_status ? effective_worker.fallback
                                 : fg_requested > fg_effective,
         true);
    text("fallback_reason",
         (effective_worker_status ? effective_worker.fallback
                                  : fg_requested > fg_effective)
             ? "requested multiplier not accepted by the runtime"
             : std::string(),
         true);
    integer("ai_pipeline_mode",
            effective_worker_status ? effective_worker.pipeline_mode : 0, true);
    const bool worker_has_output =
        effective_worker_status && ai_worker_ && ai_worker_->outputs() > 0;
    const bool nr_active_now =
        effective_worker_status
            ? (worker_has_output ? ai_worker_output_.nr_active
                                 : effective_worker.nr_active)
            : nr_ready_;
    const bool nr_processing_now =
        effective_worker_status
            ? (worker_has_output ? ai_worker_output_.nr_processing
                                 : effective_worker.nr_processing)
            : nr_ready_;
    const std::string active_features =
        effective_worker_status
            ? ((effective_worker.sr_active ? "SR " : "") +
               std::string(effective_worker.dlssg_active ? "FG " : "") +
               std::string(nr_active_now ? "NR" : ""))
            : std::string(dlss_ready_ ? "SR" : "");
    text("active_features", active_features, true);
    text("initialization_errors",
         effective_worker_status ? effective_worker.detail : std::string(), true);
    flag("nr_runtime", system_.nr_worker, true);
    flag("nr_runtime_valid", system_.nr_runtime_valid, true);
    flag("nr_initialized",
         effective_worker_status ? effective_worker.nr_initialized : nr_ready_, true);
    flag("nr_active", nr_active_now, true);
    flag("nr_processing", nr_processing_now, true);
    integer("nr_child_pid",
            effective_worker_status ? effective_worker.nr_child_pid : 0, true);
    text("nr_error",
         effective_worker_status && effective_worker.nr_error
             ? effective_worker.detail
             : (system_.nr_error.empty() ? std::string() : system_.nr_error),
         true);
    flag("nr_ready", nr_active_now, true);
    number("nr_ms",
           nr_active_now ? static_cast<double>(ai_worker_output_.nr_ms) : nr_ms_,
           true);
    text("gpu", system_.gpu.name, true);
    text("driver", system_.gpu.driver, true);
    text("link", link_type_, true);
    integer("vram_mb", static_cast<long long>(system_.gpu.vram_mb), false);
    json += '}';
    bridge_.Publish(std::move(json));
    if (streaming_ && !stream.discovering) {
        const auto consoles = streaming_->Discovered();
        std::string sig;
        for (const auto& candidate : consoles) {
            sig += candidate.address + "|" + candidate.name + "|" + candidate.status + ";";
        }
        if (sig != consoles_sig_) {
            consoles_sig_ = sig;
            PublishConsoles();
        }
    }
}

void NextApp::PublishConsoles() {
    if (!streaming_) {
        return;
    }
    const auto consoles = streaming_->Discovered();
    std::string json = "E {\"kind\":\"consoles\",\"items\":[";
    for (std::size_t i = 0; i < consoles.size(); ++i) {
        if (i > 0) {
            json += ',';
        }
        json += "{\"name\":\"" + JsonEscape(consoles[i].name) + "\",\"address\":\"" +
                JsonEscape(consoles[i].address) + "\",\"type\":\"" +
                JsonEscape(consoles[i].device_type) + "\",\"status\":\"" +
                JsonEscape(consoles[i].status) + "\"}";
    }
    json += "]}";
    bridge_.Publish(std::move(json));
}

void NextApp::PublishDevices() {
    auto escape = [](const std::string& text) {
        std::string out;
        out.reserve(text.size() + 8);
        for (const char ch : text) {
            if (ch == '"' || ch == '\\') {
                out += '\\';
                out += ch;
            } else if (static_cast<unsigned char>(ch) >= 0x20) {
                out += ch;
            }
        }
        return out;
    };

    std::string json = "E {\"kind\":\"devices\",\"audio\":[";
    const std::vector<brp::audio::DeviceInfo> audio_devices =
        brp::audio::Engine::Enumerate();
    for (std::size_t i = 0; i < audio_devices.size(); ++i) {
        if (i != 0) {
            json += ',';
        }
        json += "{\"id\":\"";
        json += escape(audio_devices[i].id);
        json += "\",\"name\":\"";
        json += escape(audio_devices[i].name);
        json += "\",\"default\":";
        json += audio_devices[i].is_default ? "true" : "false";
        json += '}';
    }

    json += "],\"monitors\":[";
    for (std::size_t i = 0; i < system_.displays.size(); ++i) {
        const DisplayInfo& display = system_.displays[i];
        if (i != 0) {
            json += ',';
        }
        char buffer[512];
        std::snprintf(buffer, sizeof(buffer),
                      "{\"index\":%zu,\"name\":\"%s\",\"width\":%d,\"height\":%d,"
                      "\"hz\":%d,\"primary\":%s}",
                      i, escape(Narrow(display.name)).c_str(), display.width,
                      display.height, display.refresh_hz,
                      display.primary ? "true" : "false");
        json += buffer;
    }

    json += "],\"gpus\":[";
    const std::vector<std::string> adapters = EnumerateAdapterNames();
    for (std::size_t i = 0; i < adapters.size(); ++i) {
        if (i != 0) {
            json += ',';
        }
        json += '"';
        json += escape(adapters[i]);
        json += '"';
    }
    json += "]}";
    bridge_.Publish(std::move(json));
}

void NextApp::PublishProfiles() {
    auto escape = [](const std::string& text) {
        std::string out;
        for (const char ch : text) {
            if (ch == '"' || ch == '\\') {
                out += '\\';
                out += ch;
            } else if (static_cast<unsigned char>(ch) >= 0x20) {
                out += ch;
            }
        }
        return out;
    };
    std::vector<Profile> profiles;
    if (host_->Profiles()) {
        host_->Profiles()->List(profiles);
    }
    std::string json = "E {\"kind\":\"profiles\",\"items\":[";
    for (std::size_t i = 0; i < profiles.size(); ++i) {
        if (i != 0) {
            json += ',';
        }
        json += "{\"id\":\"";
        json += escape(profiles[i].id);
        json += "\",\"name\":\"";
        json += escape(profiles[i].name);
        json += "\",\"default\":";
        json += profiles[i].is_default ? "true" : "false";
        json += '}';
    }
    json += "]}";
    bridge_.Publish(std::move(json));
}

void NextApp::ApplyProfileById(const std::string& id) {
    if (!host_->Profiles()) {
        Notify("Profile store is unavailable", "error");
        return;
    }
    std::vector<Profile> profiles;
    host_->Profiles()->List(profiles);
    for (const Profile& profile : profiles) {
        if (profile.id == id) {
            settings_ = profile.settings;
            // Saved presets may carry an old console address. They must not
            // change the committed console or mix its credentials with another
            // host, so the active console mirror always wins. The saved
            // address remains only a candidate until explicitly applied.
            SyncConsoleSettingsFromProfile();
            if (!Apply()) {
                SyncConsoleSettingsFromProfile();
                overlay_status_ =
                    L"Profile apply failed: " + Widen(last_apply_error_);
                overlay_status_error_ = true;
                last_overlay_update_ = -1.0;
                Notify("Profile apply failed: " + last_apply_error_,
                       "error");
                return;
            }
            overlay_status_ = L"Profile applied: " + Widen(profile.name);
            overlay_status_error_ = false;
            last_overlay_update_ = -1.0;
            Notify("Profile applied: " + profile.name, "success");
            return;
        }
    }
    Notify("Profile not found", "error");
}

void NextApp::SaveProfileByName(const std::string& requested) {
    if (!host_->Profiles()) {
        return;
    }
    std::vector<Profile> existing;
    host_->Profiles()->List(existing);
    if (existing.size() >= kMaxProfiles) {
        overlay_status_ = L"Profile limit reached (" + std::to_wstring(kMaxProfiles) +
                          L"). Delete one first.";
        overlay_status_error_ = true;
        last_overlay_update_ = -1.0;
        Notify("Profile limit reached. Delete one first.", "error");
        return;
    }
    // The shell sends a bare `profile_save`: the engine owns uniqueness so two
    // clicks can never overwrite the same "Profile 2" file.
    std::string name = requested;
    if (name.empty()) {
        for (std::size_t index = 1; name.empty(); ++index) {
            const std::string candidate = "Profile " + std::to_string(index);
            const bool taken = std::any_of(
                existing.begin(), existing.end(),
                [&candidate](const Profile& profile) { return profile.name == candidate; });
            if (!taken) {
                name = candidate;
            }
        }
    }
    Profile profile;
    profile.id = MakeProfileId(name);
    profile.name = name;
    profile.settings = host_->Settings();
    profile.created_at = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    profile.updated_at = profile.created_at;
    const Status saved = host_->Profiles()->Save(profile);
    if (!saved.ok()) {
        overlay_status_ = L"Profile save failed: " + Widen(saved.message());
        overlay_status_error_ = true;
        last_overlay_update_ = -1.0;
        Notify("Profile save failed: " + saved.message(), "error");
        return;
    }
    publish_profiles_ = true;
    overlay_status_ = L"Profile saved: " + Widen(name);
    overlay_status_error_ = false;
    last_overlay_update_ = -1.0;
    Notify("Profile saved: " + name, "success");
}

void NextApp::DeleteProfileById(const std::string& id) {
    if (!host_->Profiles() || id.empty()) {
        return;
    }
    std::vector<Profile> existing;
    host_->Profiles()->List(existing);
    std::string name;
    for (const Profile& profile : existing) {
        if (profile.id == id) {
            name = profile.name;
            break;
        }
    }
    const Status status = host_->Profiles()->Delete(id);
    if (!status.ok()) {
        overlay_status_ = L"Delete failed: " + Widen(status.message());
        overlay_status_error_ = true;
        last_overlay_update_ = -1.0;
        Notify("Could not delete the profile: " + status.message(), "error");
        return;
    }
    publish_profiles_ = true;
    overlay_status_ = name.empty() ? L"Profile deleted" : L"Profile deleted: " + Widen(name);
    overlay_status_error_ = false;
    last_overlay_update_ = -1.0;
    Notify(name.empty() ? "Profile deleted" : "Profile deleted: " + name,
           "success");
}

void NextApp::ToggleBorderlessFullscreen() {
    if (watching_ && stream_window_) {
        stream_window_->ToggleFullscreen();
        watch_fullscreen_ = stream_window_->fullscreen();
        ResizeStream();
        return;
    }
    if (!window_) {
        return;
    }
    if (window_->fullscreen()) {
        window_->ExitFullscreen();
    } else {
        window_->EnterFullscreen();
    }
    Resize();
}
void NextApp::WriteSessionReport() {
    AppPaths paths = AppPaths::Default();
    const auto path = paths.settings_file.parent_path() / "session-report.json";
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        Toast(L"Cannot write session report", true);
        return;
    }
    const StreamSnapshot stream = streaming_ ? streaming_->Snapshot() : StreamSnapshot{};
    if (stream.source_fps > 10.0) {
        stream_source_fps_ = stream.source_fps;
    }
    if (stream.source_unique_fps > 10.0) {
        stream_unique_fps_ = stream.source_unique_fps;
    }
    const DiagnosticsSnapshot diagnostics = host_->Diagnostics()->Snapshot();
    file << "{\n";
    file << "  \"app\": \"Veyla\",\n";
    file << "  \"version\": \"" << AppVersion() << "\",\n";
    file << "  \"source\": \"" << stream.console_address << "\",\n";
    file << "  \"state\": \"" << stream.state << "\",\n";
    file << "  \"connected\": " << (stream.connected ? "true" : "false") << ",\n";
    file << "  \"source_fps\": " << stream.source_fps << ",\n";
    file << "  \"decode_ms\": " << stream.decode_ms << ",\n";
    file << "  \"bitrate_kbps\": " << stream.bitrate_kbps << ",\n";
    file << "  \"loss_percent\": " << stream.loss_percent << ",\n";
    file << "  \"displayed_per_s\": " << display_rate_ << ",\n";
    file << "  \"input_loop_ms\": " << (streaming_ ? streaming_->InputResponseAvgMs() : 0.0)
         << ",\n";
    file << "  \"dlss_sr\": " << (dlss_ready_ ? "true" : "false") << ",\n";
    file << "  \"dlss_fg\": " << ((dlss_fg_ && dlss_fg_->ready()) ? "true" : "false")
         << ",\n";
    file << "  \"fg_multiplier\": " << settings_.ai.fg_multiplier << ",\n";
    file << "  \"fg_actual_multiplier\": " << fg_actual_mult_ << ",\n";
    file << "  \"fg_displayed_fps\": " << fg_fps_ << ",\n";
    file << "  \"fg_dropped\": " << fg_dropped_ << ",\n";
    file << "  \"ui_p50_ms\": " << diagnostics.frame_p50_ms << ",\n";
    file << "  \"ui_p95_ms\": " << diagnostics.frame_p95_ms << ",\n";
    file << "  \"ui_p99_ms\": " << diagnostics.frame_p99_ms << ",\n";
    file << "  \"ui_frames\": " << ui_frames_ << "\n";
    file << "}\n";
    Toast(L"Session report: " + path.wstring());
}
void NextApp::ApplyPresenterTarget() {
    if (!presenter_) {
        return;
    }
    const int target = settings_.video.render_target;
    // The stream surfaces are created later than the main presenter; apply the
    // target to them every time so a newly created surface is never left at
    // the client size. The DX12 surface resizes its swapchain, which keeps the
    // live stream intact and makes the target observable in captures.
    ApplyTargetTo(stream_presenter_.get());
    if (stream_dx12_ &&
        !stream_dx12_->SetRenderTarget(RenderTargetWidth(target),
                                       RenderTargetHeight(target))) {
        if (!render_target_failed_) {
            render_target_failed_ = true;
            Toast(L"Render target unavailable; using the window size", true);
        }
        LogPrintf(LogLevel::Warning,
                  "[next] DX12 render target %dp rejected; using window size",
                  target);
    } else {
        render_target_failed_ = false;
    }
    if (target == applied_render_target_) {
        return;
    }
    ApplyTargetTo(presenter_.get());
    applied_render_target_ = target;
}
void NextApp::StartBenchmark() {
    if (bench_active_) {
        return;
    }
    bench_saved_ = settings_;
    bench_active_ = true;
    bench_case_ = 0;
    bench_phase_ = 0;
    bench_at_ = now_;
    bench_results_.clear();
    Toast(L"Benchmark: 4 cases, about one minute");
}

void NextApp::TickBenchmark() {
    struct Case {
        int fps;
        int target;
    };
    static const Case cases[] = {{30, 1440}, {30, 2160}, {60, 1440}, {60, 2160}};
    if (!streaming_ || !presenter_) {
        bench_active_ = false;
        return;
    }
    if (bench_case_ >= 4) {
        WriteBenchReport();
        bench_active_ = false;
        settings_ = bench_saved_;
        Apply();
        if (bench_exit_) {
            window_->Close();
        }
        return;
    }
    const Case& current = cases[bench_case_];
    const StreamSnapshot snapshot = streaming_->Snapshot();

    if (bench_phase_ == 0) {
        if (bench_case_ > 0 && now_ - bench_at_ < 20.0) {
            return;
        }
        settings_.streaming.fps = current.fps;
        settings_.video.render_target = current.target;
        settings_.ai.super_resolution = false;
        settings_.ai.frame_generation = false;
        settings_.overlay.enabled = false;
        Apply();
        ApplyPresenterTarget();
        if (snapshot.connected || snapshot.connecting) {
            streaming_->Disconnect();
        }
        ConnectStream();
        bench_phase_ = 1;
        bench_at_ = now_;
        return;
    }

    if (bench_phase_ == 1) {
        if (snapshot.connected) {
            if (!watching_) {
                ToggleWatch(true);
            }
            if (now_ - bench_at_ >= 3.0) {
                bench_phase_ = 2;
                bench_at_ = now_;
                bench_shown_start_ = display_shown_.load();
                bench_source_sum_ = 0.0;
                bench_decode_sum_ = 0.0;
                bench_samples_ = 0;
            }
        } else if (now_ - bench_at_ > 20.0) {
            BenchResult result;
            result.requested_fps = current.fps;
            result.target = current.target;
            result.ok = false;
            bench_results_.push_back(result);
            ToggleWatch(false);
            streaming_->Disconnect();
            audio_.Close();
            bench_case_++;
            bench_phase_ = 0;
            bench_at_ = now_;
        }
        return;
    }

    // Measurement.
    bench_source_sum_ += snapshot.source_fps;
    bench_decode_sum_ += snapshot.decode_ms;
    ++bench_samples_;
    if (now_ - bench_at_ < 10.0) {
        return;
    }
    const double elapsed = std::max(0.001, now_ - bench_at_);
    const DiagnosticsSnapshot diagnostics = host_->Diagnostics()->Snapshot();
    BenchResult result;
    result.requested_fps = current.fps;
    result.target = current.target;
    result.ok = snapshot.connected;
    result.source_fps =
        bench_samples_ > 0 ? bench_source_sum_ / bench_samples_ : snapshot.source_fps;
    result.decode_ms =
        bench_samples_ > 0 ? bench_decode_sum_ / bench_samples_ : snapshot.decode_ms;
    result.shown_fps =
        static_cast<double>(display_shown_.load() - bench_shown_start_) / elapsed;
    result.loss_percent = snapshot.loss_percent;
    result.ui_p50 = diagnostics.frame_p50_ms;
    result.ui_p95 = diagnostics.frame_p95_ms;
    result.ui_p99 = diagnostics.frame_p99_ms;
    result.generated = 0;
    bench_results_.push_back(result);
    ToggleWatch(false);
    streaming_->Disconnect();
    audio_.Close();
    bench_case_++;
    bench_phase_ = 0;
    bench_at_ = now_;
}

void NextApp::WriteBenchReport() {
    const AppPaths paths = AppPaths::Default();
    const auto folder = paths.settings_file.parent_path();
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    const auto path = folder / ("benchmark-" + std::to_string(std::time(nullptr)) + ".json");
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        Toast(L"Cannot write benchmark report", true);
        return;
    }
    file << "{\n";
    file << "  \"app\": \"Veyla\",\n";
    file << "  \"gpu\": \"" << system_.gpu.name << "\",\n";
    file << "  \"driver\": \"" << system_.gpu.driver << "\",\n";
    if (!system_.displays.empty()) {
        file << "  \"display\": \"" << system_.displays.front().width << "x"
             << system_.displays.front().height << " @ "
             << system_.displays.front().refresh_hz << " Hz\",\n";
    }
    file << "  \"cases\": [\n";
    for (std::size_t i = 0; i < bench_results_.size(); ++i) {
        const auto& r = bench_results_[i];
        file << "    {\"requested_fps\": " << r.requested_fps
             << ", \"target\": " << r.target << ", \"ok\": " << (r.ok ? "true" : "false")
             << ", \"source_fps\": " << r.source_fps
             << ", \"shown_fps\": " << r.shown_fps << ", \"decode_ms\": " << r.decode_ms
             << ", \"loss_percent\": " << r.loss_percent << ", \"ui_p50_ms\": " << r.ui_p50
             << ", \"ui_p95_ms\": " << r.ui_p95 << ", \"ui_p99_ms\": " << r.ui_p99
             << ", \"generated\": " << r.generated << "}";
        if (i + 1 != bench_results_.size()) {
            file << ',';
        }
        file << '\n';
    }
    file << "  ],\n";
    file << "  \"note\": \"2160p targets are rendered and fitted to the desktop display\"\n";
    file << "}\n";
    Toast(L"Benchmark report: " + path.wstring());
}
void NextApp::RecordQueuePressure(const session::QueuePressureSample& sample) {
    if (!brp::diag::FrameDiagEnabled()) {
        return;
    }
    QueueDiagEvent& event = queue_diag_[static_cast<std::size_t>(queue_diag_head_)];
    event = QueueDiagEvent{};
    event.sample = sample;
    if (stream_dx12_) {
        const auto& diag = stream_dx12_->diag();
        event.wait_gpu_ms = diag.last_wait_gpu_ms;
        event.present_ms = diag.last_present_ms;
        event.backbuffer = diag.last_backbuffer_index;
    }
    if (dlss_fg_dx12_) {
        event.fg_process_ms = dlss_fg_dx12_->diag().last_process_ms;
    }
    event.fg_queue = static_cast<int>(fg_pending_.size());
    event.buffer_setting = settings_.streaming.frame_buffer;
    event.presenter_state = presenter_state_;
    event.nr_ms = nr_last_ms_;
    event.prep_ms = prep_last_ms_;
    event.pull_gap_ms = last_pull_gap_ms_;
    event.loop_wait_ms = last_loop_wait_ms_;
    event.fg_due_wait_ms = last_fg_due_wait_ms_;
    if (sample.dropped_fresh) {
        last_fresh_diag_ = event;
        have_fresh_diag_ = true;
        ++queue_diag_fresh_total_;
    }
    queue_diag_peak_ = std::max(queue_diag_peak_, sample.depth);
    queue_diag_head_ = (queue_diag_head_ + 1) % kQueueDiagCapacity;
    ++queue_diag_total_;
}

void NextApp::LogFrameDelivery(double span) {
    if (!brp::diag::FrameDiagEnabled() || !stream_dx12_) {
        return;
    }
    const auto& d = stream_dx12_->diag();
    const brp::diag::DlssFgDiag* fg =
        dlss_fg_dx12_ ? &dlss_fg_dx12_->diag() : nullptr;
    const StreamSnapshot snap =
        streaming_ ? streaming_->Snapshot() : StreamSnapshot{};
    const unsigned long long new_events =
        queue_diag_total_ >= queue_diag_seen_ ? queue_diag_total_ - queue_diag_seen_ : 0;
    queue_diag_seen_ = queue_diag_total_;
    const unsigned long long new_fresh =
        queue_diag_fresh_total_ >= queue_diag_fresh_seen_
            ? queue_diag_fresh_total_ - queue_diag_fresh_seen_
            : 0;
    queue_diag_fresh_seen_ = queue_diag_fresh_total_;
    if (ai_worker_active_ && ai_worker_) {
        LogPrintf(LogLevel::Info,
                  "aiworker: session=%llu pid=%lu submitted=%llu outputs=%llu pending=%d "
                  "gpu=%llu submit_ms=%.3f delivery_ms=%.2f delivery_p95=%.2f sr_only=%d",
                  static_cast<unsigned long long>(ai_worker_->session()),
                  ai_worker_->worker_pid(),
                  static_cast<unsigned long long>(ai_worker_->submitted()),
                  static_cast<unsigned long long>(ai_worker_->outputs()),
                  ai_worker_pending_ ? 1 : 0,
                  static_cast<unsigned long long>(ai_worker_->gpu_submitted()),
                  ai_worker_->last_submit_ms(),
                  ai_worker_last_delivery_ms_,
                  ai_worker_delivery_.Percentile(0.95),
                  ai_worker_sr_only_ ? 1 : 0);
    }
    if (settings_.ai.frame_generation &&
        (dlss_fg_dx12_ || fsr_fg_dx12_ || ai_worker_active_)) {
        brp::media::AsyncNeural::Stats async_stats{};
        if (nr_async_) {
            async_stats = nr_async_->stats();
        }
        LogPrintf(
            LogLevel::Info,
            "fgdeadline: pairs sub %d comp %d abort %d | late p50 %.2f p95 %.2f "
            "p99 %.2f max %.2f miss %llu | ready_late p50 %.2f p95 %.2f max %.2f | "
            "age p50 %.2f p95 %.2f p99 %.2f max %.2f | stages p95 nr %.2f sr %.2f "
            "fg %.2f | cause nr %llu fg %llu sr %llu submit %llu sched %llu source "
            "%llu | gate p95 %.2f qmax %d | nrasync sub %llu comp %llu fail %llu "
            "rep %llu disc %llu skip %llu stale %llu proc %.2f",
            fg_pairs_submitted_, fg_pairs_completed_, fg_pairs_aborted_,
            fg_pair_late_.Percentile(0.50), fg_pair_late_.Percentile(0.95),
            fg_pair_late_.Percentile(0.99), fg_pair_late_.Max(),
            static_cast<unsigned long long>(fg_deadline_misses_),
            fg_ready_late_.Percentile(0.50), fg_ready_late_.Percentile(0.95),
            fg_ready_late_.Max(), fg_frame_age_.Percentile(0.50),
            fg_frame_age_.Percentile(0.95), fg_frame_age_.Percentile(0.99),
            fg_frame_age_.Max(), fg_stage_nr_.Percentile(0.95),
            fg_stage_sr_.Percentile(0.95), fg_stage_fg_.Percentile(0.95),
            static_cast<unsigned long long>(fg_late_nr_),
            static_cast<unsigned long long>(fg_late_fg_),
            static_cast<unsigned long long>(fg_late_sr_),
            static_cast<unsigned long long>(fg_late_submit_),
            static_cast<unsigned long long>(fg_late_scheduler_),
            static_cast<unsigned long long>(fg_late_source_),
            fg_gate_wait_.Percentile(0.95), fg_queue_max_,
            static_cast<unsigned long long>(async_stats.submitted),
            static_cast<unsigned long long>(async_stats.completed),
            static_cast<unsigned long long>(async_stats.failed),
            static_cast<unsigned long long>(async_stats.replaced_pending),
            static_cast<unsigned long long>(async_stats.discarded_result),
            static_cast<unsigned long long>(nr_late_skips_),
            static_cast<unsigned long long>(nr_stale_results_),
            async_stats.last_process_ms);
    }
    LogPrintf(
        LogLevel::Info,
        "frame: wgpu p50 %.2f p95 %.2f p99 %.2f max %.2f calls %llu blocked %llu "
        "timeouts %llu | fence p95 %.2f max %.2f | begin p95 %.2f | reset "
        "%.2f/%.2f | record p95 %.2f acquire p95 %.2f | close %.2f exec %.2f signal %.2f | "
        "present p50 %.2f p95 %.2f "
        "p99 %.2f max %.2f calls %llu hrfail %llu hr 0x%08lX flags %d bb %d | pint p95 %.2f sint p95 %.2f | "
        "waitable p95 %.2f calls %llu timeouts %llu | framewait p95 %.2f | fgwait "
        "p95 %.2f | nr p95 %.2f prep p95 %.2f | q3ev %llu (+%llu) q3frm fresh %llu stale %llu dup %llu peak %d | fg "
        "proc p95 %.2f wait p95 %.2f qmax %d late %llu itemdrop %llu gendrop %d realdrop %d gatepolls %llu | "
        "pairs sub %d comp %d abort %d resident p95 %.2f | uniq recv %llu sub %llu rej %llu disc %llu dup %llu | "
        "cadence p50 %.1f p95 %.1f | loop p95 %.2f | out %.1f fps",
        d.wait_gpu.Percentile(0.50), d.wait_gpu.Percentile(0.95),
        d.wait_gpu.Percentile(0.99), d.wait_gpu.Max(),
        static_cast<unsigned long long>(d.wait_calls),
        static_cast<unsigned long long>(d.wait_blocked),
        static_cast<unsigned long long>(d.wait_timeouts),
        d.fence_wait.Percentile(0.95), d.fence_wait.Max(),
        d.begin_total.Percentile(0.95), d.allocator_reset.Mean(),
        d.list_reset.Mean(), d.record.Percentile(0.95),
        d.acquire.Percentile(0.95), d.list_close.Mean(), d.execute.Mean(),
        d.signal.Mean(), d.present.Percentile(0.50),
        d.present.Percentile(0.95), d.present.Percentile(0.99), d.present.Max(),
        static_cast<unsigned long long>(d.present_calls),
        static_cast<unsigned long long>(d.present_fail),
        static_cast<unsigned long>(d.last_present_hr), d.last_present_flags,
        d.last_backbuffer_index,
        d.present_interval.Percentile(0.95), d.submit_interval.Percentile(0.95),
        d.waitable.Percentile(0.95),
        static_cast<unsigned long long>(d.waitable_calls),
        static_cast<unsigned long long>(d.waitable_timeouts),
        stream_frame_wait_.Percentile(0.95), fg_due_wait_.Percentile(0.95),
        nr_process_.Percentile(0.95), prep_.Percentile(0.95),
        static_cast<unsigned long long>(queue_diag_total_), new_events,
        static_cast<unsigned long long>(snap.queue3_fresh_drops),
        static_cast<unsigned long long>(snap.queue3_stale_drops),
        static_cast<unsigned long long>(snap.queue3_duplicate_drops),
        queue_diag_peak_, fg ? fg->process_total.Percentile(0.95) : 0.0,
        fg ? fg->entry_wait.Percentile(0.95) : 0.0, fg_queue_max_,
        static_cast<unsigned long long>(fg_deadline_misses_),
        static_cast<unsigned long long>(fg_pairs_dropped_),
        fg_generated_drops_,
        fg_real_drops_,
        static_cast<unsigned long long>(fg_gate_blocks_),
        fg_pairs_submitted_, fg_pairs_completed_, fg_pairs_aborted_,
        fg_gate_wait_.Percentile(0.95),
        streaming_ ? static_cast<unsigned long long>(streaming_->UniqueReceived()) : 0ULL,
        streaming_ ? static_cast<unsigned long long>(streaming_->UniqueSubmitted()) : 0ULL,
        streaming_ ? static_cast<unsigned long long>(streaming_->UniqueDrops()) : 0ULL,
        streaming_ ? static_cast<unsigned long long>(streaming_->UniqueDiscarded()) : 0ULL,
        streaming_ ? static_cast<unsigned long long>(streaming_->DuplicateDrops()) : 0ULL,
        source_interval_diag_.Percentile(0.50),
        source_interval_diag_.Percentile(0.95),
        loop_wait_.Percentile(0.95),
        static_cast<double>(display_rate_));
    if (new_events > 0 && queue_diag_total_ > 0) {
        const int last = (queue_diag_head_ + kQueueDiagCapacity - 1) % kQueueDiagCapacity;
        const QueueDiagEvent& e = queue_diag_[static_cast<std::size_t>(last)];
        LogPrintf(
            LogLevel::Info,
            "q3last: seq %llu depth %d allowed %d remaining %d cfg %d age %.1f/%.1f "
            "headdup %d anydup %d | drop total %d unique_any %d fresh_any %d stale_any %d dup_any "
            "%d emergency %d target %d | prev_wgpu %.2f prev_present %.2f prev_fgproc %.2f "
            "prev_nr %.2f prev_prep %.2f fgqueue %d bb %d state %d pullgap %.1f loopwait %.1f fgdue %.1f span %.1f",
            static_cast<unsigned long long>(e.sample.seq), e.sample.depth,
            e.sample.allowed, e.sample.remaining_depth,
            e.sample.configured_buffer, e.sample.oldest_age_ms,
            e.sample.newest_age_ms, e.sample.head_duplicate ? 1 : 0,
            e.sample.any_duplicate ? 1 : 0, e.sample.dropped_total,
            e.sample.dropped_unique ? 1 : 0, e.sample.dropped_fresh ? 1 : 0,
            e.sample.dropped_stale ? 1 : 0, e.sample.dropped_duplicate ? 1 : 0,
            e.sample.emergency_raised ? 1 : 0, e.sample.target_raised ? 1 : 0,
            e.wait_gpu_ms, e.present_ms, e.fg_process_ms, e.nr_ms, e.prep_ms,
            e.fg_queue, e.backbuffer, e.presenter_state, e.pull_gap_ms,
            e.loop_wait_ms, e.fg_due_wait_ms, span);
    }
    if (new_fresh > 0 && have_fresh_diag_) {
        const QueueDiagEvent& e = last_fresh_diag_;
        LogPrintf(
            LogLevel::Info,
            "q3fresh: events %llu depth %d allowed %d remaining %d cfg %d age "
            "%.1f/%.1f anydup %d | drop total %d unique_any %d fresh_any %d stale_any %d dup_any "
            "%d | prev_wgpu %.2f prev_present %.2f prev_fgproc %.2f prev_nr %.2f prev_prep %.2f "
            "fgqueue %d bb %d state %d pullgap %.1f loopwait %.1f fgdue %.1f",
            static_cast<unsigned long long>(queue_diag_fresh_total_), e.sample.depth,
            e.sample.allowed, e.sample.remaining_depth, e.sample.configured_buffer,
            e.sample.oldest_age_ms, e.sample.newest_age_ms,
            e.sample.any_duplicate ? 1 : 0, e.sample.dropped_total,
            e.sample.dropped_unique ? 1 : 0, e.sample.dropped_fresh ? 1 : 0,
            e.sample.dropped_stale ? 1 : 0, e.sample.dropped_duplicate ? 1 : 0,
            e.wait_gpu_ms, e.present_ms, e.fg_process_ms, e.nr_ms, e.prep_ms,
            e.fg_queue, e.backbuffer, e.presenter_state, e.pull_gap_ms,
            e.loop_wait_ms, e.fg_due_wait_ms);
    }
}

void NextApp::RecordVideoShown() {
    content_changed_ = true;
    display_shown_.fetch_add(1);
    if (last_video_shown_at_ >= 0.0) {
        const double interval_ms = (now_ - last_video_shown_at_) * 1000.0;
        if (interval_ms > 0.0 && interval_ms < 1000.0) {
            video_intervals_.Add(interval_ms);
        }
    }
    last_video_shown_at_ = now_;
}
}  // namespace brp::next
