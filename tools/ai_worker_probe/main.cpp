#include "media/ai_worker_client.h"
#include "media/gpu_frame_lease.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {

std::wstring ExeDirectory() {
    wchar_t path[MAX_PATH] = {};
    if (::GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) {
        return {};
    }
    std::wstring text = path;
    const std::size_t slash = text.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : text.substr(0, slash);
}

Microsoft::WRL::ComPtr<ID3D12Device> CreateDevice() {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return {};
    }
    for (UINT i = 0; i < 16; ++i) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (desc.VendorId != 0x10DE) {
            continue;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        if (SUCCEEDED(::D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                                          IID_PPV_ARGS(&device)))) {
            return device;
        }
    }
    return {};
}

struct GpuInput {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    Microsoft::WRL::ComPtr<ID3D11Device5> device5;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context4;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture[2];
    Microsoft::WRL::ComPtr<ID3D11Fence> fence;
    HANDLE texture_handle[2] = {};
    HANDLE fence_handle = nullptr;
    std::uint64_t value = 0;
    int slot = 0;
    int next_slot = 0;

    ~GpuInput() {
        for (HANDLE handle : texture_handle) {
            if (handle) {
                ::CloseHandle(handle);
            }
        }
        if (fence_handle) {
            ::CloseHandle(fence_handle);
        }
    }

    bool Init(int width, int height) {
        D3D_FEATURE_LEVEL level{};
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1,
                                            D3D_FEATURE_LEVEL_11_0};
        if (FAILED(::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                                           D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                       levels, 2, D3D11_SDK_VERSION, &device, &level,
                                       &context))) {
            return false;
        }
        if (FAILED(device.As(&device5)) || FAILED(context.As(&context4))) {
            return false;
        }
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(width);
        desc.Height = static_cast<UINT>(height);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags =
            D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        for (int i = 0; i < 2; ++i) {
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture[i]))) {
                return false;
            }
            Microsoft::WRL::ComPtr<IDXGIResource1> dxgi;
            if (FAILED(texture[i].As(&dxgi)) ||
                FAILED(dxgi->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                                &texture_handle[i]))) {
                return false;
            }
        }
        if (FAILED(device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED,
                                        IID_PPV_ARGS(&fence))) ||
            FAILED(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                             &fence_handle))) {
            return false;
        }
        return true;
    }

    bool Upload(const std::vector<std::uint8_t>& rgba, int width, int height) {
        slot = next_slot;
        next_slot ^= 1;
        if (!context4 || !texture[slot] || !fence ||
            rgba.size() != static_cast<std::size_t>(width) * height * 4u) {
            return false;
        }
        context->UpdateSubresource(texture[slot].Get(), 0, nullptr, rgba.data(),
                                   static_cast<UINT>(width) * 4u, 0);
        value = fence->GetCompletedValue() + 1;
        if (FAILED(context4->Signal(fence.Get(), value))) {
            return false;
        }
        context->Flush();
        return true;
    }
};

double Percentile(std::vector<double> values, double p) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const std::size_t at = static_cast<std::size_t>(
        std::clamp(p, 0.0, 1.0) * static_cast<double>(values.size() - 1));
    return values[at];
}

std::vector<std::uint8_t> MakeFrame(int width, int height, int phase) {
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(width) * height * 4u);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t at = (static_cast<std::size_t>(y) * width + x) * 4u;
            rgba[at + 0] = static_cast<std::uint8_t>((x + phase * 9) & 0xFF);
            rgba[at + 1] = static_cast<std::uint8_t>((y + phase * 5) & 0xFF);
            rgba[at + 2] = static_cast<std::uint8_t>(((x ^ y) + phase * 3) & 0xFF);
            rgba[at + 3] = 255;
        }
    }
    return rgba;
}

}  // namespace

int main(int argc, char** argv) {
    const auto has_arg = [&](const char* name) {
        for (int i = 1; i < argc; ++i) {
            if (std::strcmp(argv[i], name) == 0) {
                return true;
            }
        }
        return false;
    };
    const bool nr = has_arg("--nr");
    const bool fsr = has_arg("--fsr");
    const bool proxy = has_arg("--proxy");
    const bool gpu = has_arg("--gpu");
    int multiplier = proxy ? 4 : 2;
    if (const char* mult = std::getenv("BRP_PROBE_MULT")) {
        const int parsed = std::atoi(mult);
        if (parsed >= 2 && parsed <= 6) {
            multiplier = parsed;
        }
    }
    const std::wstring exe_dir = ExeDirectory();
    brp::media::AiWorkerClient::Config config;
    config.input_w = 1920;
    config.input_h = 1080;
    config.sr_in_w = fsr ? 1706 : 1920;
    config.sr_in_h = fsr ? 960 : 1080;
    config.sr_out_w = 2560;
    config.sr_out_h = 1440;
    auto env_int = [](const char* name, int fallback) {
        if (const char* value = std::getenv(name)) {
            const int parsed = std::atoi(value);
            if (parsed > 0) {
                return parsed;
            }
        }
        return fallback;
    };
    config.input_w = env_int("BRP_PROBE_IN_W", config.input_w);
    config.input_h = env_int("BRP_PROBE_IN_H", config.input_h);
    config.sr_in_w = env_int("BRP_PROBE_SR_IN_W",
                             fsr ? (config.input_w * 8) / 9 : config.input_w);
    config.sr_in_h = env_int("BRP_PROBE_SR_IN_H",
                             fsr ? (config.input_h * 8) / 9 : config.input_h);
    config.sr_out_w = env_int("BRP_PROBE_OUT_W", config.sr_out_w);
    config.sr_out_h = env_int("BRP_PROBE_OUT_H", config.sr_out_h);
    config.preset = 11;
    config.quality = 2;
    config.fg_multiplier = multiplier;
    config.frame_generation = !fsr;
    config.sm86_proxy = proxy;
    config.gpu_input = gpu;
    config.neural_render = nr;
    config.use_fsr = fsr;
    config.fsr_quality = 1;
    config.fsr_sharpness = 0.3f;
    config.fsr_dir = (std::filesystem::path(exe_dir) / ".." / ".." / "third_party" /
                     "amd-fsr" / "signedbin")
                        .lexically_normal()
                        .wstring();
    config.worker_exe = (std::filesystem::path(exe_dir) / L"veyla-ai-worker.exe").wstring();
    config.ngx_dir = exe_dir;
    if (!std::filesystem::exists(std::filesystem::path(exe_dir) / L"nvngx_dlss.dll")) {
        config.ngx_dir =
            (std::filesystem::path(exe_dir).parent_path() / L"Release").wstring();
    }
    config.nr_dir = (std::filesystem::path(exe_dir) / ".." / ".." / "third_party" /
                     "neuralscreen" / "native")
                        .lexically_normal()
                        .wstring();
    if (const wchar_t* override_dir = _wgetenv(L"BRP_NR_DIR")) {
        if (override_dir && *override_dir) {
            config.nr_dir = override_dir;
        }
    }
    config.dlssg_dir = config.nr_dir;
    config.fg_proxy_dir = config.nr_dir;
    config.log_dir = (std::filesystem::temp_directory_path() / "opencode" / "phase25")
                         .wstring();
    std::error_code ec;
    std::filesystem::create_directories(config.log_dir, ec);
    config.session = 100;

    Microsoft::WRL::ComPtr<ID3D12Device> device = CreateDevice();
    if (!device) {
        std::fprintf(stderr, "[probe] no D3D12 NVIDIA device\n");
        return 2;
    }
    GpuInput gpu_input;
    if (gpu && !gpu_input.Init(config.input_w, config.input_h)) {
        std::fprintf(stderr, "[probe] cannot create the shared GPU input\n");
        return 2;
    }

    brp::media::AiWorkerClient client;
    std::string detail;
    if (!client.Start(config, detail)) {
        std::fprintf(stderr, "[probe] start failed: %s\n", detail.c_str());
        return 3;
    }
    std::printf("[probe] worker pid=%lu\n", client.worker_pid());
    {
        const auto& status = client.status();
        std::printf(
            "[probe] status ready=%d sr=%d fg=%d proxy_present=%d mapped=%d "
            "ready=%d requested=%d effective=%d max=%d generated=%d nr=%d detail=%s\n",
            status.worker_ready ? 1 : 0, status.sr_active ? 1 : 0,
            status.dlssg_active ? 1 : 0, status.proxy_present ? 1 : 0,
            status.proxy_mapped ? 1 : 0, status.proxy_ready ? 1 : 0,
            status.requested_multiplier, status.effective_multiplier,
            status.max_multiplier, status.generated, status.nr_active ? 1 : 0,
            status.detail.c_str());
        std::printf("[probe] gpu_input=%d\n", status.gpu_input ? 1 : 0);
    }

    bool ok = true;
    int pairs = 0;
    std::vector<double> submit_ms;
    std::vector<double> delivery_ms;
    std::vector<double> sr_ms;
    std::vector<double> fg_ms;
    const bool quiet = std::getenv("BRP_PROBE_QUIET") != nullptr;
    const int switch_at =
        std::getenv("BRP_PROBE_SWITCH_AT") ? std::atoi(std::getenv("BRP_PROBE_SWITCH_AT")) : -1;
    const int switch_mult =
        std::getenv("BRP_PROBE_SWITCH_MULT") ? std::atoi(std::getenv("BRP_PROBE_SWITCH_MULT")) : 2;
    int frame_count = 4;
    if (const char* count = std::getenv("BRP_PROBE_FRAMES")) {
        frame_count = std::max(1, std::atoi(count));
    }
    const auto lease_state = std::make_shared<brp::media::GpuFrameLeaseState>(2);
    for (int frame_index = 0; frame_index < frame_count; ++frame_index) {
        brp::media::DecodedFrame frame;
        frame.id = 1000 + frame_index;
        frame.width = config.input_w;
        frame.height = config.input_h;
        auto rgba = MakeFrame(frame.width, frame.height, frame_index);
        if (gpu) {
            if (!gpu_input.Upload(rgba, frame.width, frame.height)) {
                std::fprintf(stderr, "[probe] GPU upload failed\n");
                ok = false;
                break;
            }
            frame.gpu_shared = gpu_input.texture_handle[gpu_input.slot];
            frame.gpu_fence = gpu_input.fence_handle;
            frame.gpu_fence_value = gpu_input.value;
            frame.gpu_lease =
                std::make_shared<brp::media::GpuFrameLease>(lease_state, gpu_input.slot, nullptr);
        } else {
            frame.rgba = std::move(rgba);
        }
        const auto submit_started = std::chrono::steady_clock::now();
        if (frame_index == switch_at) {
            client.SetFgMultiplier(switch_mult);
            std::printf("[probe] switch multiplier to %dx at frame=%d\n", switch_mult,
                        frame_index);
        }
        if (!client.Submit(frame, frame_index == 0, detail)) {
            std::fprintf(stderr, "[probe] submit failed: %s\n", detail.c_str());
            ok = false;
            break;
        }
        const auto submit_done = std::chrono::steady_clock::now();
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        brp::media::AiWorkerClient::Output output;
        bool received = false;
        while (std::chrono::steady_clock::now() < deadline) {
            if (client.Poll(output)) {
                received = true;
                break;
            }
            ::Sleep(5);
        }
        const auto delivery_done = std::chrono::steady_clock::now();
        const double submit_sample =
            std::chrono::duration<double, std::milli>(submit_done - submit_started)
                .count();
        const double delivery_sample =
            std::chrono::duration<double, std::milli>(delivery_done - submit_done)
                .count();
        submit_ms.push_back(submit_sample);
        delivery_ms.push_back(delivery_sample);
        sr_ms.push_back(output.sr_ms);
        fg_ms.push_back(output.fg_ms);
        if (!received) {
            std::fprintf(stderr, "[probe] output timeout frame=%d\n", frame_index);
            ok = false;
            break;
        }
        if (output.frame_id != frame.id || output.handle_count <= 0) {
            std::fprintf(stderr, "[probe] invalid output id=%llu expected=%llu count=%d\n",
                         static_cast<unsigned long long>(output.frame_id),
                         static_cast<unsigned long long>(frame.id), output.handle_count);
            ok = false;
            break;
        }
        for (int i = 0; i < output.handle_count; ++i) {
            Microsoft::WRL::ComPtr<ID3D12Resource> resource;
            const HRESULT hr = device->OpenSharedHandle(output.handles[i],
                                                        IID_PPV_ARGS(&resource));
            if (FAILED(hr) || !resource) {
                std::fprintf(stderr,
                             "[probe] OpenSharedHandle failed frame=%d index=%d hr=0x%08lX\n",
                             frame_index, i, static_cast<unsigned long>(hr));
                ok = false;
                break;
            }
        }
        if (!quiet) {
            std::printf("[probe] pair frame=%llu set=%d generated=%d kind=%d handles=%d "
                        "submit=%.3fms delivery=%.3fms sr=%.2fms fg=%.2fms\n",
                        static_cast<unsigned long long>(output.frame_id), output.set,
                        output.generated, output.kind, output.handle_count,
                        submit_sample, delivery_sample, output.sr_ms, output.fg_ms);
        }
        if (proxy && frame_index > 0 &&
            output.generated <
                ((switch_at >= 0 && frame_index >= switch_at) ? switch_mult
                                                              : multiplier) -
                    1) {
            std::fprintf(stderr,
                         "[probe] proxy requested %dx but worker returned %d generated\n",
                         (switch_at >= 0 && frame_index >= switch_at) ? switch_mult
                                                                     : multiplier,
                         output.generated);
            ok = false;
        }
        client.Consume(output.set, output.kind);
        ++pairs;
    }
    client.Stop();
    std::printf("[probe] pairs=%d submitted=%llu outputs=%llu worker_alive=%d\n", pairs,
                static_cast<unsigned long long>(client.submitted()),
                static_cast<unsigned long long>(client.outputs()),
                client.alive() ? 1 : 0);
    std::printf(
        "[probe] summary input=%dx%d sr=%dx%d->%dx%d frames=%d submit_p50=%.3f "
        "submit_p95=%.3f delivery_p50=%.3f delivery_p95=%.3f sr_p50=%.2f "
        "sr_p95=%.2f fg_p50=%.2f fg_p95=%.2f\n",
        config.input_w, config.input_h, config.sr_in_w, config.sr_in_h,
        config.sr_out_w, config.sr_out_h, pairs,
        Percentile(submit_ms, 0.50), Percentile(submit_ms, 0.95),
        Percentile(delivery_ms, 0.50), Percentile(delivery_ms, 0.95),
        Percentile(sr_ms, 0.50), Percentile(sr_ms, 0.95),
        Percentile(fg_ms, 0.50), Percentile(fg_ms, 0.95));
    return ok && pairs == frame_count ? 0 : 1;
}
