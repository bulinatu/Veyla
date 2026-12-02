#include "media/fg_proxy.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>

namespace brp::media {
namespace {

namespace fs = std::filesystem;

std::atomic<bool> g_loaded{false};
std::atomic<bool> g_attempted{false};
std::wstring g_proxy_path;
std::wstring g_feature_dir;
std::string g_detail;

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

std::wstring ExeDirectory() {
    wchar_t path[MAX_PATH] = {};
    if (::GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) {
        return {};
    }
    return fs::path(path).parent_path().wstring();
}

std::wstring LocalAppData() {
    const wchar_t* value = _wgetenv(L"LOCALAPPDATA");
    if (value && *value) {
        return value;
    }
    wchar_t path[MAX_PATH] = {};
    if (::SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, path) == S_OK) {
        return path;
    }
    return ExeDirectory();
}

std::wstring ModulePath(HMODULE module) {
    if (!module) {
        return {};
    }
    wchar_t path[MAX_PATH] = {};
    if (::GetModuleFileNameW(module, path, MAX_PATH) == 0) {
        return {};
    }
    return path;
}

bool CopyProxyTree(const fs::path& source, const fs::path& destination,
                   std::string& detail) {
    std::error_code ec;
    fs::create_directories(destination, ec);
    if (ec) {
        detail = "cannot create " + destination.string() + ": " + ec.message();
        return false;
    }
    for (fs::recursive_directory_iterator it(source, ec), end; it != end;
         it.increment(ec)) {
        if (ec) {
            detail = "cannot enumerate " + source.string() + ": " + ec.message();
            return false;
        }
        if (!it->is_regular_file(ec)) {
            continue;
        }
        const fs::path relative = fs::relative(it->path(), source, ec);
        if (ec) {
            continue;
        }
        const std::wstring name = it->path().filename().wstring();
        if (it->path().parent_path().filename() == L"logs" ||
            name.ends_with(L".bak") || name.ends_with(L".log")) {
            continue;
        }
        const fs::path target = destination / relative;
        fs::create_directories(target.parent_path(), ec);
        if (ec) {
            detail = "cannot create " + target.parent_path().string() + ": " +
                     ec.message();
            return false;
        }
        fs::copy_file(it->path(), target, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            detail = "cannot copy " + target.string() + ": " + ec.message();
            return false;
        }
    }
    return true;
}

bool HasProxyRole(HMODULE module) {
    return module && ::GetProcAddress(module, "DlssgProxy_Role") != nullptr;
}

}  // namespace

bool ResolveDlssgProxyLayout(const std::wstring& feature_dir,
                             DlssgProxyLayout* layout) {
    if (!layout) {
        return false;
    }
    *layout = {};
    if (feature_dir.empty()) {
        return false;
    }
    const fs::path base(feature_dir);
    const fs::path roots[] = {base / L"fg", base};
    for (const auto& root : roots) {
        std::error_code ec;
        fs::path dll = root / L"version.dll";
        if (!fs::exists(dll, ec)) {
            dll = root / L"winmm.dll";
        }
        if (!fs::exists(dll, ec)) {
            continue;
        }
        if (!fs::exists(root / L"dlssg_sm86.ini", ec) ||
            !fs::exists(root / L"dlssg_sm86" / L"runtime" /
                             L"nvngx_dlssg.dll",
                         ec)) {
            continue;
        }
        layout->valid = true;
        layout->root = root.wstring();
        layout->dll = dll.wstring();
        return true;
    }
    return false;
}

bool DlssgProxyLoaded() {
    return g_loaded.load();
}

const std::wstring& DlssgProxyPath() {
    return g_proxy_path;
}

const std::string& DlssgProxyDetail() {
    return g_detail;
}

bool DlssgProxyReadyIn(const std::wstring& feature_dir) {
    (void)feature_dir;
    // A loader/backend JSONL is diagnostic output, not proof of a successful
    // handshake. The backend module is the only process-local evidence that
    // the proxy actually armed; otherwise NGX must stay on the official path.
    return ::GetModuleHandleW(L"sm86_backend.dll") != nullptr;
}

bool DlssgProxyReady() {
    return DlssgProxyReadyIn(g_feature_dir);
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
    if (!DlssgProxyReadyIn(feature_dir)) {
        // Loading the game-facing NGX loader is what arms the proxy's runtime
        // redirect and backend import in a game. It does not initialize NGX.
        const std::wstring core = NgxCoreDirectory();
        if (!core.empty()) {
            const std::wstring loader = core + L"\\nvngx.dll";
            ::LoadLibraryExW(loader.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        }
    }
    const int steps = std::max(1, timeout_ms / 20);
    for (int i = 0; i < steps; ++i) {
        if (DlssgProxyReadyIn(feature_dir)) {
            detail.clear();
            g_detail = "proxy backend ready";
            return true;
        }
        ::Sleep(20);
    }
    const fs::path dir(feature_dir);
    detail = "proxy mapped but backend handshake did not complete";
    detail += "; dir=" + dir.string();
    detail += "; proxy=" + fs::path(g_proxy_path).string();
    detail += "; backend=" +
              (dir / L"fg" / L"dlssg_sm86" / L"backend" / L"sm86_backend.dll")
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
    g_detail = detail;
    return false;
}

bool LoadDlssgProxy(const std::wstring& feature_dir, std::string& detail) {
    if (g_loaded.load()) {
        return true;
    }
    g_feature_dir = feature_dir;
    for (const wchar_t* name : {L"winmm.dll", L"version.dll",
                                L"veyla_fg_proxy.dll"}) {
        if (HMODULE existing = ::GetModuleHandleW(name)) {
            if (HasProxyRole(existing)) {
                g_proxy_path = ModulePath(existing);
                g_loaded.store(true);
                g_detail = "proxy already resident";
                detail.clear();
                return true;
            }
        }
    }
    if (feature_dir.empty()) {
        detail = "DLSS-G feature directory is empty";
        g_detail = detail;
        return false;
    }
    if (g_attempted.exchange(true)) {
        detail = "DLSS-G MFG proxy already attempted";
        g_detail = detail;
        return false;
    }

    DlssgProxyLayout layout;
    if (!ResolveDlssgProxyLayout(feature_dir, &layout)) {
        detail = "version.dll or winmm.dll proxy layout not found";
        g_detail = detail;
        return false;
    }
    const fs::path fg(layout.root);
    const fs::path source(layout.dll);
    std::error_code ec;

    // Map NVAPI first: the proxy identifies the physical GPU and installs its
    // architecture redirect from it. This is not an NGX initialization.
    HMODULE nvapi = ::LoadLibraryW(L"nvapi64.dll");
    std::fprintf(stderr, "[fgproxy] nvapi=%p err=%lu\n", nvapi,
                 ::GetLastError());

    HMODULE module = ::LoadLibraryExW(source.c_str(), nullptr,
                                      LOAD_WITH_ALTERED_SEARCH_PATH);
    if (HasProxyRole(module)) {
        g_proxy_path = ModulePath(module);
        g_loaded.store(true);
        g_detail = "proxy loaded from " + source.filename().string();
        detail.clear();
        std::fprintf(stderr, "[fgproxy] source=%ls role=ok\n", source.c_str());
        return true;
    }
    if (module) {
        // Windows returned the real system winmm because its base name is
        // already resident. Drop the extra reference; the renamed copy below
        // is the only safe way to map the proxy in this process.
        ::FreeLibrary(module);
    }

    // The AI worker imports WINMM.dll and calls timeBeginPeriod(), so the
    // system module is normally resident before this loader runs. The proxy
    // package ships a byte-identical copy under a unique name for exactly this
    // case.
    fs::path copy_dir = fg;
    fs::path copy = copy_dir / L"veyla_fg_proxy.dll";
    bool need_copy = !fs::exists(copy, ec);
    if (!need_copy) {
        std::error_code size_ec;
        const auto source_size = fs::file_size(source, size_ec);
        const auto copy_size = size_ec ? 0 : fs::file_size(copy, size_ec);
        if (size_ec || source_size != copy_size) {
            need_copy = true;
        }
    }
    if (need_copy) {
        std::error_code copy_ec;
        fs::copy_file(source, copy, fs::copy_options::overwrite_existing, copy_ec);
        if (copy_ec) {
            // Read-only install: stage the whole fg tree under LocalAppData so
            // the proxy still resolves its INI, backend and kernels relative
            // to its own module.
            const fs::path cache = fs::path(LocalAppData()) / L"Veyla" / L"runtime" /
                                   L"fg-proxy";
            std::string cache_detail;
            if (!CopyProxyTree(fg, cache, cache_detail)) {
                detail = "cannot create fg\\veyla_fg_proxy.dll: " +
                         copy_ec.message() + "; cache: " + cache_detail;
                g_detail = detail;
                return false;
            }
            copy_dir = cache;
            copy = copy_dir / L"veyla_fg_proxy.dll";
            if (!fs::exists(copy, ec)) {
                fs::copy_file(cache / source.filename(), copy,
                              fs::copy_options::overwrite_existing, copy_ec);
            }
            if (copy_ec || !fs::exists(copy, ec)) {
                detail = "cannot stage fg\\veyla_fg_proxy.dll: " +
                         copy_ec.message();
                g_detail = detail;
                return false;
            }
            std::fprintf(stderr, "[fgproxy] staged read-only runtime at %ls\n",
                         cache.c_str());
        }
    }

    module = ::LoadLibraryExW(copy.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!HasProxyRole(module)) {
        if (module) {
            ::FreeLibrary(module);
        }
        detail = "cannot load fg\\veyla_fg_proxy.dll (" +
                 LastErrorText(::GetLastError()) + ")";
        g_detail = detail;
        std::fprintf(stderr, "[fgproxy] copy=%ls handle=%p role=missing err=%lu\n",
                     copy.c_str(), module, ::GetLastError());
        return false;
    }
    g_proxy_path = copy.wstring();
    g_loaded.store(true);
    g_detail = "proxy loaded from " + copy.string();
    detail.clear();
    std::fprintf(stderr, "[fgproxy] copy=%ls handle=%p role=ok\n", copy.c_str(),
                 module);
    return true;
}

}  // namespace brp::media
