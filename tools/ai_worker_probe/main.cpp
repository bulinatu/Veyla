#include "media/ai_worker_client.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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
    const bool nr = argc > 1 && std::string(argv[1]) == "--nr";
    const bool fsr = argc > 1 && std::string(argv[1]) == "--fsr";
    const bool proxy = argc > 1 && std::string(argv[1]) == "--proxy";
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
    config.preset = 11;
    config.quality = 2;
    config.fg_multiplier = multiplier;
    config.frame_generation = !fsr;
    config.sm86_proxy = proxy;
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
    }

    bool ok = true;
    int pairs = 0;
    for (int frame_index = 0; frame_index < 4; ++frame_index) {
        brp::media::DecodedFrame frame;
        frame.id = 1000 + frame_index;
        frame.width = config.input_w;
        frame.height = config.input_h;
        frame.rgba = MakeFrame(frame.width, frame.height, frame_index);
        if (!client.Submit(frame, frame_index == 0, detail)) {
            std::fprintf(stderr, "[probe] submit failed: %s\n", detail.c_str());
            ok = false;
            break;
        }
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
        std::printf("[probe] pair frame=%llu set=%d generated=%d kind=%d handles=%d\n",
                    static_cast<unsigned long long>(output.frame_id), output.set,
                    output.generated, output.kind, output.handle_count);
        if (proxy && frame_index > 0 && output.generated < multiplier - 1) {
            std::fprintf(stderr,
                         "[probe] proxy requested %dx but worker returned %d generated\n",
                         multiplier, output.generated);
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
    return ok && pairs == 4 ? 0 : 1;
}
