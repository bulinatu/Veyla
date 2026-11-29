// Smoke test: native in-process DLSS Frame Generation on D3D12, presented by
// the pure DX12 surface. No console, no input, no clicks.

#include "media/dx12_video.h"
#include "media/fg_proxy.h"
#include "media/nv_dlss_fg.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <intrin.h>
#include <timeapi.h>
#include <string>
#include <thread>
#include <vector>

// extern "C" {
// __declspec(dllexport) extern const UINT D3D12SDKVersion = 620;
// __declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
// }

namespace {

using ProxyInstallFn = int(__fastcall*)(HMODULE, void*, unsigned char);

static int CallProxyInstall(void* fn, HMODULE backend, void* context) {
    try {
        return reinterpret_cast<ProxyInstallFn>(fn)(backend, context, 0);
    } catch (const std::exception& e) {
        std::printf("forced backend exception: %s\n", e.what());
        return -2;
    } catch (...) {
        std::printf("forced backend unknown exception\n");
        return -3;
    }
}

extern "C" void NgxErrorProbe(const char* file, unsigned line, const char* func,
                              const char* format, ...) {
    const uintptr_t sp =
        reinterpret_cast<uintptr_t>(_AddressOfReturnAddress());
    const char* category = *reinterpret_cast<const char**>(sp + 8 + 0x20);
    const char* name = *reinterpret_cast<const char**>(sp + 8 + 0x28);
    std::fprintf(stderr, "[ngxerr] %s:%u %s fmt=%s category=%s name=%s\n",
                 file ? file : "", line, func ? func : "",
                 format ? format : "", category ? category : "",
                 name ? name : "");
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_DESTROY) {
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

std::vector<std::uint8_t> Frame(int width, int height, int tick) {
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(width) * height * 4);
    const int bar = (tick * 12) % (width + 300) - 150;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * width + x) * 4;
            std::uint8_t r = static_cast<std::uint8_t>(18 + (x * 90 / width));
            std::uint8_t g = static_cast<std::uint8_t>(22 + (y * 90 / height));
            std::uint8_t b = 52;
            if (x >= bar && x < bar + 120) {
                r = 200;
                g = 170;
                b = 255;
            }
            if (((x / 24) + (y / 24)) % 2 == 0) {
                r = static_cast<std::uint8_t>(r + 24);
                g = static_cast<std::uint8_t>(g + 24);
            }
            rgba[i + 0] = r;
            rgba[i + 1] = g;
            rgba[i + 2] = b;
            rgba[i + 3] = 255;
        }
    }
    return rgba;
}

}  // namespace

int main(int argc, char** argv) {
    // The app-local proxy is mapped through the static winmm import before
    // main. Give its DllMain init-once a full second before the first winmm
    // call, so this thread cannot observe the init as pending and skip it.
    ::Sleep(1000);
    ::timeBeginPeriod(1);
    // Diagnostic: some proxy builds initialize the backend on the first call
    // through a forwarded winmm export. Hammer that entry point and watch for
    // the backend module before touching NGX.
    for (int i = 0; i < 200; ++i) {
        ::timeBeginPeriod(1);
        if (::GetModuleHandleW(L"sm86_backend.dll") != nullptr) {
            std::printf("backend ready after %d winmm calls\n", i + 1);
            break;
        }
        ::Sleep(50);
    }
    {
        wchar_t path[MAX_PATH] = {};
        HMODULE winmm = ::GetModuleHandleW(L"winmm.dll");
        if (winmm) {
            ::GetModuleFileNameW(winmm, path, MAX_PATH);
        }
        int role = -1;
        if (winmm) {
            using RoleFn = int (*)();
            if (auto role_fn = reinterpret_cast<RoleFn>(
                    ::GetProcAddress(winmm, "DlssgProxy_Role"))) {
                role = role_fn();
            }
        }
        std::printf("winmm: %ls role=%d\n", path, role);
    }

    const std::wstring feature_dir =
        argc > 1 ? std::wstring(argv[1], argv[1] + std::strlen(argv[1]))
                 : L"nr\\native";
    const int multiplier = argc > 2 ? std::atoi(argv[2]) : 2;
    const bool shared_mode = argc > 3 && std::string(argv[3]) == "shared";
    const bool zero_motion = argc > 4 && std::string(argv[4]) == "zero";
    const bool no_interp = argc > 5 && std::string(argv[5]) == "nointerp";

    // The proxy has to see the D3D/DXGI/NVAPI loads, not just NGX: map it
    // before any graphics device exists.
    std::string proxy_detail;
    if (brp::media::LoadDlssgProxy(feature_dir, proxy_detail)) {
        std::printf("MFG proxy loaded (up to 6x)\n");
    } else {
        std::printf("MFG proxy not loaded: %s\n", proxy_detail.c_str());
    }
    if (std::getenv("VEYLA_FG_PROXY_WAIT") != nullptr) {
        ::Sleep(15000);
    }

    // Force the proxy's own backend installer. The proxy's DllMain sometimes
    // returns without loading sm86_backend.dll; this internal entry point
    // (RVA 0x327D0 in the bundled 0.4.2 winmm.dll) loads, validates and
    // installs the backend. rdx is unused by that function; r8b=1 selects the
    // normal install path.
    if (std::getenv("VEYLA_FORCE_ONCE") != nullptr) {
        if (HMODULE winmm = ::GetModuleHandleW(L"winmm.dll")) {
            if (::GetModuleHandleW(L"sm86_backend.dll") == nullptr) {
                auto* once = reinterpret_cast<unsigned char*>(winmm) + 0xD9600;
                DWORD old = 0;
                if (::VirtualProtect(once, 8, PAGE_READWRITE, &old)) {
                    *reinterpret_cast<unsigned long long*>(once) = 0;
                    ::VirtualProtect(once, 8, old, &old);
                }
                using InitProxyFn = void (*)();
                auto init = reinterpret_cast<InitProxyFn>(
                    reinterpret_cast<unsigned char*>(winmm) + 0x3B7D0);
                init();
                ::Sleep(1000);
                std::printf("forced once backend=%p\n",
                            ::GetModuleHandleW(L"sm86_backend.dll"));
            }
        }
    }

    if (std::getenv("VEYLA_PRIME_RUNTIME") != nullptr) {
        if (HMODULE winmm = ::GetModuleHandleW(L"winmm.dll")) {
            wchar_t proxy_path[MAX_PATH] = {};
            ::GetModuleFileNameW(winmm, proxy_path, MAX_PATH);
            const std::filesystem::path runtime =
                std::filesystem::path(proxy_path).parent_path() /
                L"dlssg_sm86" / L"runtime" / L"nvngx_dlssg.dll";
            HMODULE rt = ::LoadLibraryExW(runtime.c_str(), nullptr,
                                          LOAD_WITH_ALTERED_SEARCH_PATH);
            ::Sleep(500);
            std::printf("primed runtime=%p backend=%p err=%lu\n", rt,
                        ::GetModuleHandleW(L"sm86_backend.dll"),
                        ::GetLastError());
        }
    }

    Microsoft::WRL::ComPtr<ID3D11Device> d3d11;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL level{};
    if (FAILED(::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &d3d11, &level, &context))) {
        std::fprintf(stderr, "D3D11CreateDevice failed\n");
        return 1;
    }

    brp::media::NvDlssFg fg;
    std::string detail;
    bool fg_started = false;
    for (int attempt = 0; attempt < 40 && !fg_started; ++attempt) {
        if (attempt > 0) {
            ::Sleep(500);
        }
        detail.clear();
        fg_started =
            fg.Start(d3d11.Get(), feature_dir, 1920, 1080, multiplier, detail);
        if (!fg_started) {
            std::fprintf(stderr, "Start attempt %d: %s\n", attempt + 1,
                         detail.c_str());
        }
    }
    if (!fg_started) {
        return 2;
    }

    // Temporary diagnostic: the 310.9 validator reports only a generic
    // MissingInput. Replace its logger with one that prints the resource name
    // passed as the second stack argument.
    if (HMODULE rt = ::GetModuleHandleW(L"nvngx_dlssg.dll")) {
        auto logger = reinterpret_cast<void*>(&NgxErrorProbe);
        BYTE* target = reinterpret_cast<BYTE*>(rt) + 0xD910;
        DWORD old = 0;
        if (::VirtualProtect(target, 16, PAGE_EXECUTE_READWRITE, &old)) {
            BYTE patch[12] = {0x48, 0xB8};
            std::memcpy(patch + 2, &logger, 8);
            patch[10] = 0xFF;
            patch[11] = 0xE0;
            std::memcpy(target, patch, sizeof(patch));
            ::VirtualProtect(target, 16, old, &old);
            std::printf("NGX error logger hooked\n");
        }
    }
    std::printf("DLSS-G started: %dx, generated %d%s\n", fg.requested_multiplier(),
                fg.actual_generated(), shared_mode ? " (shared input)" : "");

    // Two rotating shared textures, like the DLSS SR output slots the shell
    // feeds in production.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> shared_textures[2];
    HANDLE shared_handles[2] = {nullptr, nullptr};
    if (shared_mode) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = 1920;
        desc.Height = 1080;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED |
                         D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        for (int i = 0; i < 2; ++i) {
            if (FAILED(d3d11->CreateTexture2D(&desc, nullptr, &shared_textures[i]))) {
                std::fprintf(stderr, "shared texture %d failed\n", i);
                return 5;
            }
            Microsoft::WRL::ComPtr<IDXGIResource1> resource;
            if (FAILED(shared_textures[i].As(&resource)) ||
                FAILED(resource->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                                    &shared_handles[i]))) {
                std::fprintf(stderr, "shared handle %d failed\n", i);
                return 5;
            }
        }
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"VeylaDlssgProbe";
    ::RegisterClassExW(&wc);
    RECT rect{0, 0, 1280, 720};
    ::AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = ::CreateWindowExW(0, wc.lpszClassName, L"Veyla DLSS-G native probe",
                                  WS_OVERLAPPEDWINDOW, 80, 80, rect.right - rect.left,
                                  rect.bottom - rect.top, nullptr, nullptr, wc.hInstance,
                                  nullptr);
    if (!hwnd) {
        std::fprintf(stderr, "CreateWindowEx failed\n");
        return 3;
    }
    ::ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    ::UpdateWindow(hwnd);

    brp::Dx12Video video;
    if (!video.Init(hwnd, 1280, 720, d3d11.Get(), detail)) {
        std::fprintf(stderr, "Dx12Video: %s\n", detail.c_str());
        return 4;
    }

    int presented = 0;
    int failures = 0;
    const auto started = std::chrono::steady_clock::now();
    for (int tick = 0; tick < 120; ++tick) {
        MSG msg{};
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) {
                tick = 100000;
                break;
            }
        }
        auto rgba = Frame(1920, 1080, tick);
        // The test pattern moves the bar 12 px per tick; feed the same global
        // motion the shell estimates for a video pan. "zero" leaves the field
        // empty so the runtime's own OFA has to estimate the motion.
        if (zero_motion) {
            if (no_interp) {
                fg.SetGlobalMotion(0.0f, 0.0f, false);
            }
        } else {
            fg.SetGlobalMotion(12.0f, 0.0f, !no_interp);
        }
        bool processed = false;
        if (shared_mode) {
            const int slot = tick & 1;
            context->UpdateSubresource(shared_textures[slot].Get(), 0, nullptr,
                                       rgba.data(), 1920 * 4, 0);
            context->Flush();
            processed = fg.ProcessShared(shared_handles[slot], 1920, 1080,
                                         tick == 0, detail);
        } else {
            processed = fg.Process(rgba.data(), 1920, 1080, tick == 0, detail);
        }
        if (!processed) {
            ++failures;
            if (failures < 4) {
                std::fprintf(stderr, "Process: %s\n", detail.c_str());
            }
            continue;
        }
        int generated_index = 0;
        for (const auto& frame : fg.Frames()) {
            if (!frame.shared) {
                continue;
            }
            if (!video.DrawShared(frame.shared, 1920, 1080, false)) {
                std::fprintf(stderr, "DrawShared: %s\n", video.status().c_str());
                tick = 100000;
                break;
            }
            if (!frame.generated && tick == 59) {
                video.CaptureToBmp("dlssg_native_probe_prev.bmp");
            }
            if (tick == 60 && !frame.generated) {
                video.CaptureToBmp("dlssg_native_probe.bmp");
            }
            if (tick == 60 && frame.generated) {
                char path[80] = {};
                std::snprintf(path, sizeof(path),
                              "dlssg_native_probe_gen_%d.bmp", generated_index);
                video.CaptureToBmp(path);
                ++generated_index;
            }
            if (!video.Present(false)) {
                std::fprintf(stderr, "Present failed\n");
                tick = 100000;
                break;
            }
            ++presented;
            std::this_thread::sleep_for(std::chrono::milliseconds(7));
        }
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    std::printf("presented %d frames in %.2f s (%.1f fps), failures %d, generated %d\n",
                presented, seconds, presented / seconds, failures, fg.actual_generated());
    ::DestroyWindow(hwnd);
    return presented > 0 ? 0 : 5;
}
