#include "media/fg_proxy.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>

namespace brp::media {
namespace {

std::atomic<bool> g_loaded{false};
std::atomic<bool> g_attempted{false};

std::string LastErrorText(DWORD error) {
    return "error " + std::to_string(error);
}

std::wstring NgxCoreDirectory() {
    wchar_t path[1024] = {};
    DWORD size = sizeof(path);
    if (::RegGetValueW(HKEY_LOCAL_MACHINE,
                       L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",
                       L"FullPath", RRF_RT_REG_SZ, nullptr, path, &size) ==
            ERROR_SUCCESS &&
        path[0]) {
        return path;
    }
    return {};
}

}  // namespace

bool DlssgProxyLoaded() {
    return g_loaded.load();
}

bool DlssgProxyReady() {
    if (::GetModuleHandleW(L"sm86_backend.dll") != nullptr) {
        return true;
    }
    wchar_t exe[MAX_PATH] = {};
    if (::GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) {
        return false;
    }
    const std::filesystem::path base =
        std::filesystem::path(exe).parent_path();
    const std::filesystem::path log =
        base / L"dlssg_sm86" / L"logs" /
        (L"loader_" + std::to_wstring(::GetCurrentProcessId()) + L".jsonl");
    std::error_code ec;
    if (std::filesystem::exists(log, ec)) {
        const auto size = std::filesystem::file_size(log, ec);
        if (!ec && size > 0) {
            return true;
        }
    }
    return false;
}

bool EnsureDlssgProxyReady(const std::wstring& feature_dir, int timeout_ms,
                           std::string& detail) {
    if (!DlssgProxyLoaded()) {
        std::string load_detail;
        if (!LoadDlssgProxy(feature_dir, load_detail)) {
            detail = "proxy not loaded: " + load_detail;
            return false;
        }
    }
    // Loading the game-facing NGX loader is what arms the proxy's runtime
    // redirect and backend import in a game. It does not initialize NGX.
    if (!DlssgProxyReady()) {
        const std::wstring core = NgxCoreDirectory();
        if (!core.empty()) {
            const std::wstring loader = core + L"\\nvngx.dll";
            ::LoadLibraryExW(loader.c_str(), nullptr,
                             LOAD_WITH_ALTERED_SEARCH_PATH);
        }
    }
    const int steps = std::max(1, timeout_ms / 20);
    for (int i = 0; i < steps; ++i) {
        if (DlssgProxyReady()) {
            detail.clear();
            return true;
        }
        ::Sleep(20);
    }
    wchar_t exe[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::filesystem::path base =
        std::filesystem::path(exe).parent_path();
    detail = "proxy mapped but backend handshake did not complete";
    detail += "; exe=" + base.string();
    detail += "; backend=" +
              (base / L"dlssg_sm86" / L"backend" / L"sm86_backend.dll")
                  .string();
    detail += "; winmm=" +
              std::to_string(reinterpret_cast<std::uintptr_t>(
                  ::GetModuleHandleW(L"winmm.dll")));
    detail += "; backend_module=" +
              std::to_string(reinterpret_cast<std::uintptr_t>(
                  ::GetModuleHandleW(L"sm86_backend.dll")));
    detail += "; _nvngx=" +
              std::to_string(reinterpret_cast<std::uintptr_t>(
                  ::GetModuleHandleW(L"_nvngx.dll")));
    detail += "; nvngx=" +
              std::to_string(reinterpret_cast<std::uintptr_t>(
                  ::GetModuleHandleW(L"nvngx.dll")));
    detail += "; last_error=" + std::to_string(::GetLastError());
    return false;
}

bool LoadDlssgProxy(const std::wstring& feature_dir, std::string& detail) {
    if (g_loaded.load()) {
        return true;
    }
    // The production layout puts the proxy beside the rendering EXE, where the
    // loader maps it through the engine's winmm import before wWinMain. If it
    // is already active, there is nothing to load and no second (standby)
    // proxy to create.
    if (HMODULE existing = ::GetModuleHandleW(L"winmm.dll")) {
        if (::GetProcAddress(existing, "DlssgProxy_Role") != nullptr) {
            g_loaded.store(true);
            detail.clear();
            return true;
        }
    }
    if (feature_dir.empty()) {
        detail = "DLSS-G feature directory is empty";
        return false;
    }
    // One attempt is enough: a second load cannot repair an antivirus block or
    // a missing runtime, and retrying every session start only costs time.
    if (g_attempted.exchange(true)) {
        detail = "DLSS-G MFG proxy already attempted";
        return false;
    }

    const std::filesystem::path dir(feature_dir);
    const std::filesystem::path fg = dir / L"fg";
    const std::filesystem::path source = fg / L"winmm.dll";
    std::error_code ec;
    if (!std::filesystem::exists(source, ec)) {
        detail = "fg\\winmm.dll not found";
        return false;
    }
    if (!std::filesystem::exists(fg / L"dlssg_sm86" / L"runtime" /
                                     L"nvngx_dlssg.dll",
                                 ec)) {
        detail = "fg\\dlssg_sm86\\runtime\\nvngx_dlssg.dll not found";
        return false;
    }

    // Map the NGX core first. The proxy then sees it in the module list at
    // DllMain and detours its Init exports directly; if it instead has to wait
    // for a later LoadLibrary, the first Init can race the detour and report
    // OutOfDate. Loading the core does not initialize NGX.
    // NVAPI is the module the proxy uses to identify the physical GPU and to
    // install its architecture redirect. Map it first so the proxy sees it at
    // DllMain instead of racing a later load by DXGI.
    HMODULE nvapi = ::LoadLibraryW(L"nvapi64.dll");
    std::fprintf(stderr, "[fgproxy] nvapi=%p err=%lu\n", nvapi,
                 ::GetLastError());

    // Load by the original name first: the proxy identifies its role from the
    // module name (winmm -> MFG proxy). This succeeds when the system winmm is
    // not resident yet, which is why the engine does not import winmm.
    HMODULE module = ::LoadLibraryExW(source.c_str(), nullptr,
                                      LOAD_WITH_ALTERED_SEARCH_PATH);
    wchar_t module_path[MAX_PATH] = {};
    if (module) {
        ::GetModuleFileNameW(module, module_path, MAX_PATH);
    }
    HMODULE existing_winmm = ::GetModuleHandleW(L"winmm.dll");
    std::fprintf(stderr,
                 "[fgproxy] source=%ls handle=%p path=%ls winmm=%p role=%p err=%lu\n",
                 source.c_str(), module, module_path, existing_winmm,
                 module ? ::GetProcAddress(module, "DlssgProxy_Role") : nullptr,
                 ::GetLastError());
    if (module && ::GetProcAddress(module, "DlssgProxy_Role") != nullptr) {
        g_loaded.store(true);
        detail.clear();
        return true;
    }
    if (module) {
        // The loader returned the real system winmm; drop the extra reference.
        ::FreeLibrary(module);
    }

    // System winmm was already resident (a host process or a debugger loaded
    // it). Windows de-duplicates by base name, so load a byte-identical copy
    // under another name; the proxy's role then falls back to its copy mode.
    const std::filesystem::path copy = fg / L"veyla_fg_proxy.dll";
    bool need_copy = !std::filesystem::exists(copy, ec);
    if (!need_copy) {
        std::error_code size_ec;
        const auto source_size = std::filesystem::file_size(source, size_ec);
        const auto copy_size = size_ec ? 0 : std::filesystem::file_size(copy, size_ec);
        if (size_ec || source_size != copy_size) {
            need_copy = true;
        }
    }
    if (need_copy) {
        std::error_code copy_ec;
        std::filesystem::copy_file(source, copy,
                                   std::filesystem::copy_options::overwrite_existing,
                                   copy_ec);
        if (copy_ec && !std::filesystem::exists(copy, ec)) {
            detail = "cannot create fg\\veyla_fg_proxy.dll: " + copy_ec.message();
            return false;
        }
    }

    // LOAD_WITH_ALTERED_SEARCH_PATH resolves the proxy's own dependencies from
    // its folder without changing the process-wide DLL search directories.
    module = ::LoadLibraryExW(copy.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    std::fprintf(stderr, "[fgproxy] copy=%ls handle=%p role=%p err=%lu\n",
                 copy.c_str(), module,
                 module ? ::GetProcAddress(module, "DlssgProxy_Role") : nullptr,
                 ::GetLastError());
    if (!module) {
        detail = "cannot load fg\\veyla_fg_proxy.dll (" +
                 LastErrorText(::GetLastError()) + ")";
        return false;
    }
    g_loaded.store(true);
    detail.clear();
    return true;
}

}  // namespace brp::media
