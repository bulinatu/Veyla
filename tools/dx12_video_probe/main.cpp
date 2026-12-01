// Standalone smoke test for the DX12 video surface. Creates a window, draws a
// moving pattern for a few seconds and exits; no input, no clicks.

#include "media/dx12_video.h"
#include "media/gpu_frame_lease.h"

#include <windows.h>

#include <d3d11.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

// Agility SDK opt-in: load D3D12Core.dll from .\D3D12\ so shader model 6.6+
// and the debug layer are available regardless of the inbox runtime.
extern "C" {
__declspec(dllexport) extern const UINT D3D12SDKVersion = 620;
__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
}

namespace {

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_DESTROY) {
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

std::vector<std::uint8_t> Frame(int width, int height, int tick) {
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(width) * height * 4);
    const int bar = (tick * 8) % (width + 200) - 100;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * width + x) * 4;
            std::uint8_t r = static_cast<std::uint8_t>(20 + (x * 120 / width));
            std::uint8_t g = static_cast<std::uint8_t>(24 + (y * 120 / height));
            std::uint8_t b = 48;
            if (x >= bar && x < bar + 140) {
                r = 190;
                g = 160;
                b = 255;
            }
            if (((x / 40) + (y / 40) + tick / 20) % 2 == 0) {
                r = static_cast<std::uint8_t>(r + 20);
                g = static_cast<std::uint8_t>(g + 20);
            }
            rgba[i + 0] = r;
            rgba[i + 1] = g;
            rgba[i + 2] = b;
            rgba[i + 3] = 255;
        }
    }
    return rgba;
}

// Regression check for the shared-handle cache: a stable producer ring must
// be opened once and then hit from cache. The DLSS-G path exposes more than
// four handles; the old four-entry cache missed and evicted every round.
bool RunSharedCacheTest(HWND hwnd, int texture_count = 8, int rounds = 3) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL level{};
    if (FAILED(::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &device, &level, &context))) {
        std::fprintf(stderr, "shared-cache: D3D11CreateDevice failed\n");
        return false;
    }

    brp::Dx12Video video;
    std::string detail;
    if (!video.Init(hwnd, 1280, 720, device.Get(), detail)) {
        std::fprintf(stderr, "shared-cache: Dx12Video::Init: %s\n", detail.c_str());
        return false;
    }

    const int kTextures = texture_count;
    std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> textures(kTextures);
    std::vector<HANDLE> handles(kTextures, nullptr);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 1920;
    desc.Height = 1080;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags =
        D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    for (int i = 0; i < kTextures; ++i) {
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &textures[i]))) {
            std::fprintf(stderr, "shared-cache: texture %d failed\n", i);
            return false;
        }
        Microsoft::WRL::ComPtr<IDXGIResource1> resource;
        if (FAILED(textures[i].As(&resource)) ||
            FAILED(resource->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                                &handles[i]))) {
            std::fprintf(stderr, "shared-cache: handle %d failed\n", i);
            return false;
        }
    }

    for (int round = 0; round < rounds; ++round) {
        for (int i = 0; i < kTextures; ++i) {
            if (!video.DrawShared(handles[i], 1920, 1080, false)) {
                std::fprintf(stderr, "shared-cache: DrawShared %d/%d: %s\n", round, i,
                             video.status().c_str());
                return false;
            }
            video.Present(false);
        }
    }
    video.ResetSharedCache();
    for (HANDLE& handle : handles) {
        if (handle) {
            ::CloseHandle(handle);
            handle = nullptr;
        }
    }
    const unsigned long long hits = video.shared_cache_hits();
    const unsigned long long misses = video.shared_cache_misses();
    const unsigned long long evictions = video.shared_cache_evictions();
    std::printf("shared-cache: textures %d rounds %d hits %llu misses %llu "
                "evictions %llu\n",
                kTextures, rounds, hits, misses, evictions);
    const unsigned long long expected_misses =
        static_cast<unsigned long long>(kTextures);
    const unsigned long long expected_hits =
        static_cast<unsigned long long>(kTextures) *
        static_cast<unsigned long long>(rounds > 0 ? rounds - 1 : 0);
    const unsigned long long expected_evictions =
        texture_count > 32
            ? static_cast<unsigned long long>(texture_count - 32) *
                  static_cast<unsigned long long>(rounds)
            : 0;
    return misses == expected_misses && hits == expected_hits &&
           evictions == expected_evictions;
}

// Deterministic cross-API lifetime check: a D3D11 producer writes a shared
// texture and signals a shared fence; the DX12 surface queues a wait before
// sampling. The lease passed with the draw is held by the DX12 surface until
// ResetSharedCache retires the consumer fence.
bool RunCrossApiTest(HWND hwnd) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL level{};
    if (FAILED(::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &device, &level, &context))) {
        std::fprintf(stderr, "cross-api: D3D11CreateDevice failed\n");
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D11Device5> device5;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context4;
    if (FAILED(device.As(&device5)) || FAILED(context.As(&context4))) {
        std::fprintf(stderr, "cross-api: D3D11.4 fence interfaces unavailable\n");
        return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 1920;
    desc.Height = 1080;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags =
        D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) ||
        FAILED(device->CreateRenderTargetView(texture.Get(), nullptr, &rtv))) {
        std::fprintf(stderr, "cross-api: shared texture creation failed\n");
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGIResource1> resource;
    HANDLE texture_handle = nullptr;
    if (FAILED(texture.As(&resource)) ||
        FAILED(resource->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                            &texture_handle))) {
        std::fprintf(stderr, "cross-api: shared texture handle failed\n");
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Fence> fence;
    HANDLE fence_handle = nullptr;
    if (FAILED(device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED,
                                    IID_PPV_ARGS(&fence))) ||
        FAILED(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                         &fence_handle))) {
        ::CloseHandle(texture_handle);
        std::fprintf(stderr, "cross-api: shared fence creation failed\n");
        return false;
    }

    brp::Dx12Video video;
    std::string detail;
    if (!video.Init(hwnd, 1280, 720, device.Get(), detail)) {
        ::CloseHandle(fence_handle);
        ::CloseHandle(texture_handle);
        std::fprintf(stderr, "cross-api: Dx12Video::Init: %s\n", detail.c_str());
        return false;
    }

    brp::media::GpuFrameLeasePool pool(2);
    auto first = pool.TryAcquire();
    auto second = pool.TryAcquire();
    if (!first || !second) {
        std::fprintf(stderr, "cross-api: lease acquisition failed\n");
        return false;
    }
    const int slot = first->slot();

    const float color[4] = {0.15f, 0.25f, 0.65f, 1.0f};
    context->ClearRenderTargetView(rtv.Get(), color);
    const std::uint64_t value = 1;
    if (FAILED(context4->Signal(fence.Get(), value))) {
        std::fprintf(stderr, "cross-api: producer signal failed\n");
        return false;
    }
    context->Flush();

    const bool drawn = video.DrawShared(texture_handle, 1920, 1080, false,
                                        fence_handle, value, first);
    first.reset();
    if (!drawn) {
        std::fprintf(stderr, "cross-api: DrawShared: %s\n", video.status().c_str());
        return false;
    }
    // The DX12 consumer still owns the first lease; the second lease is held by
    // this test. No slot may be reclaimed yet.
    if (pool.ref_count(slot) != 1) {
        std::fprintf(stderr, "cross-api: consumer lease released too early\n");
        return false;
    }
    if (pool.TryAcquire()) {
        std::fprintf(stderr, "cross-api: slot reused while consumer pending\n");
        return false;
    }
    video.ResetSharedCache();
    if (pool.ref_count(slot) != 0) {
        std::fprintf(stderr, "cross-api: consumer lease not retired on reset\n");
        return false;
    }
    second.reset();
    if (pool.outstanding_total() != 0) {
        std::fprintf(stderr, "cross-api: lease drain incomplete\n");
        return false;
    }

    ::CloseHandle(fence_handle);
    ::CloseHandle(texture_handle);
    std::printf("cross-api: producer fence + lease retirement passed\n");
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    ::SetProcessDPIAware();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"VeylaDx12Probe";
    if (!::RegisterClassExW(&wc)) {
        std::fprintf(stderr, "RegisterClassEx failed\n");
        return 1;
    }
    RECT rect{0, 0, 1280, 720};
    ::AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = ::CreateWindowExW(0, wc.lpszClassName, L"Veyla DX12 probe",
                                  WS_OVERLAPPEDWINDOW, 80, 80, rect.right - rect.left,
                                  rect.bottom - rect.top, nullptr, nullptr, wc.hInstance,
                                  nullptr);
    if (!hwnd) {
        std::fprintf(stderr, "CreateWindowEx failed\n");
        return 1;
    }
    ::ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    ::UpdateWindow(hwnd);

    if (argc > 1 && std::string(argv[1]) == "--shared-cache") {
        const bool ok = RunSharedCacheTest(hwnd);
        ::DestroyWindow(hwnd);
        return ok ? 0 : 3;
    }
    if (argc > 1 && std::string(argv[1]) == "--cross-api") {
        const bool ok = RunCrossApiTest(hwnd);
        ::DestroyWindow(hwnd);
        return ok ? 0 : 3;
    }
    if (argc > 1 && std::string(argv[1]) == "--cache-evict") {
        const bool ok = RunSharedCacheTest(hwnd, 40, 1);
        ::DestroyWindow(hwnd);
        return ok ? 0 : 3;
    }

    brp::Dx12Video video;
    std::string detail;
    if (!video.Init(hwnd, 1280, 720, nullptr, detail)) {
        std::fprintf(stderr, "Dx12Video::Init: %s\n", detail.c_str());
        return 1;
    }
    std::printf("shader model %s\n", video.shader_model().c_str());

    const int width = 1920;
    const int height = 1080;
    const auto started = std::chrono::steady_clock::now();
    int presented = 0;
    for (int tick = 0; tick < 240; ++tick) {
        MSG msg{};
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) {
                tick = 100000;
                break;
            }
        }
        auto rgba = Frame(width, height, tick);
        if (!video.DrawCpu(rgba.data(), width, height, false)) {
            std::fprintf(stderr, "DrawCpu failed: %s\n", video.status().c_str());
            break;
        }
        if (tick == 60) {
            video.CaptureToBmp("C:\\Users\\Cosmin\\AppData\\Local\\Temp\\opencode\\dx12_video_probe.bmp");
        }
        if (!video.Present(false)) {
            std::fprintf(stderr, "Present failed\n");
            break;
        }
        ++presented;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    std::printf("presented %d frames in %.2f s = %.1f fps, refresh holds %llu, lag %.2f ms\n",
                presented, seconds, presented / seconds, video.refresh_holds(),
                video.present_lag_ms());
    ::DestroyWindow(hwnd);
    return presented > 0 ? 0 : 2;
}
