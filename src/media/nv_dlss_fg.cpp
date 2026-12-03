#include "media/nv_dlss_fg.h"
#include "media/fg_proxy.h"
#include "media/ngx_state.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include <nvsdk_ngx.h>

namespace brp::media {
namespace {

constexpr unsigned long long kAppId = 0x0876232Cull;

double NowMs() {
    using clock = std::chrono::steady_clock;
    static const clock::time_point start = clock::now();
    return std::chrono::duration<double, std::milli>(clock::now() - start).count();
}

std::wstring ExeDirectory() {
    wchar_t path[MAX_PATH] = {};
    if (::GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) {
        return {};
    }
    std::wstring text = path;
    const std::size_t slash = text.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : text.substr(0, slash);
}

std::wstring NgxCoreDirectory() {
    wchar_t path[1024] = {};
    DWORD size = sizeof(path);
    if (::RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",
                       L"FullPath", RRF_RT_REG_SZ, nullptr, path, &size) == ERROR_SUCCESS &&
        path[0]) {
        return path;
    }
    return {};
}

void NVSDK_CONV NgxLogCallback(const char* message,
                                NVSDK_NGX_Logging_Level level,
                                NVSDK_NGX_Feature) {
    std::fprintf(stderr, "[ngx:%d] %s\n", static_cast<int>(level),
                 message != nullptr ? message : "");
}

using InitFn = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*,
                                             ID3D12Device*,
                                             const NVSDK_NGX_FeatureCommonInfo*,
                                             NVSDK_NGX_Version);
using InitProjectFn = NVSDK_NGX_Result(NVSDK_CONV*)(
    const char*, NVSDK_NGX_EngineType, const char*, const wchar_t*, ID3D12Device*,
    const NVSDK_NGX_FeatureCommonInfo*, NVSDK_NGX_Version);
using GetCapFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using CreateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*,
                                                NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                                NVSDK_NGX_Handle**);
using EvalFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*,
                                              const NVSDK_NGX_Handle*,
                                              const NVSDK_NGX_Parameter*,
                                              PFN_NVSDK_NGX_ProgressCallback);
using ReleaseFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);

}  // namespace

struct NvDlssFg::Api {
    HMODULE module = nullptr;
    InitFn init = nullptr;
    InitProjectFn init_project = nullptr;
    GetCapFn get_cap = nullptr;
    CreateFn create = nullptr;
    EvalFn evaluate = nullptr;
    ReleaseFn release = nullptr;
};

NvDlssFg::NvDlssFg() = default;

NvDlssFg::~NvDlssFg() {
    Stop();
}

void NvDlssFg::StartCapture(int frames, const std::string& directory) {
    capture_remaining_ = std::max(0, frames);
    capture_index_ = 0;
    capture_dir_ = directory;
    if (capture_remaining_ <= 0 || capture_dir_.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(capture_dir_, ec);
    if (ec) {
        capture_remaining_ = 0;
        return;
    }
    for (const auto& entry : std::filesystem::directory_iterator(capture_dir_, ec)) {
        if (ec) {
            break;
        }
        const std::string name = entry.path().filename().string();
        if (name.rfind("fg-", 0) == 0 || name == "capture.jsonl") {
            std::filesystem::remove(entry.path(), ec);
        }
    }
}

bool NvDlssFg::Start(ID3D11Device* device, const std::wstring& feature_dir, int width,
                     int height, int multiplier, std::string& detail,
                     ID3D12Device* shared_device12, bool official_only) {
    Stop();
    if (!device || width <= 0 || height <= 0) {
        detail = "DLSS-G needs a device and a frame size";
        return false;
    }
    device_ = device;
    shared_device12_ = shared_device12;
    width_ = width;
    height_ = height;
    official_only_ = official_only;
    requested_multiplier_ = std::clamp(multiplier, 2, 6);
    // official_only is the safe 2x fallback. It must not silently claim the
    // requested multiplier: callers publish requested and effective separately.
    multiplier_ = official_only ? 2 : requested_multiplier_;
    const std::filesystem::path dir(feature_dir);
    const std::wstring core_dir = NgxCoreDirectory();
    // The 0.4.x proxy packages ship their own 310.9.16 runtime. Asking NGX for
    // the driver-store nvngx_dlssg.dll bypasses that redirect (the proxy sees a
    // concrete generation-A path and forwards it), which is exactly the
    // 0xBAD/generation-A failure. When the proxy is active, point NGX at the
    // proxy's bundled runtime instead.
    std::filesystem::path proxy_runtime;
    DlssgProxyLayout proxy_layout;
    if (ResolveDlssgProxyLayout(dir.wstring(), &proxy_layout)) {
        proxy_runtime = std::filesystem::path(proxy_layout.root) /
                        L"dlssg_sm86" / L"runtime" / L"nvngx_dlssg.dll";
    }
    std::filesystem::path feature = dir / L"nvngx_dlssg.dll";
    std::wstring feature_root = dir.wstring();
    std::error_code ec;
    if (DlssgProxyLoaded() && !proxy_runtime.empty() &&
        std::filesystem::exists(proxy_runtime, ec)) {
        feature = proxy_runtime;
        feature_root = proxy_runtime.parent_path().wstring();
    } else if (!core_dir.empty()) {
        const std::filesystem::path driver_feature =
            std::filesystem::path(core_dir) / L"nvngx_dlssg.dll";
        if (std::filesystem::exists(driver_feature, ec)) {
            feature = driver_feature;
            feature_root = core_dir;
        }
    }
    if (!std::filesystem::exists(feature, ec)) {
        detail = "nvngx_dlssg.dll not found in " + dir.string();
        return false;
    }
    feature_dir_ = feature_root;
    // Make the proxy's bundled runtime resident before NGX asks for its
    // feature. The NGX core otherwise opens the driver-store generation-A
    // nvngx_dlssg.dll by absolute path, bypassing the proxy redirect.
    if (DlssgProxyLoaded() && feature == proxy_runtime) {
        HMODULE primed = ::LoadLibraryExW(
            feature.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS |
                LOAD_LIBRARY_SEARCH_USER_DIRS);
        if (!primed) {
            detail = "cannot load the proxy bundled runtime (error " +
                     std::to_string(::GetLastError()) + ")";
            return false;
        }
    }
    if (!EnsureDevice(detail)) {
        return false;
    }
    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_USER_DIRS);
    ::AddDllDirectory(dir.c_str());
    if (!feature_root.empty() &&
        _wcsicmp(feature_root.c_str(), dir.c_str()) != 0) {
        ::AddDllDirectory(feature_root.c_str());
    }
    if (!core_dir.empty()) {
        ::AddDllDirectory(core_dir.c_str());
    }
    std::wstring core_path = core_dir + L"\\_nvngx.dll";
    if (DlssgProxyLoaded() && !official_only_ && !core_dir.empty()) {
        // The SM86 proxy is designed around the game-facing NGX loader. Load
        // it after the proxy so its load triggers the backend handshake,
        // instead of bypassing it with _nvngx.dll. A failed proxy handshake
        // takes the official _nvngx.dll path so its stale hooks cannot poison
        // the 2x fallback.
        const std::wstring loader = core_dir + L"\\nvngx.dll";
        if (::GetFileAttributesW(loader.c_str()) != INVALID_FILE_ATTRIBUTES) {
            core_path = loader;
        }
    }
    if (core_dir.empty() ||
        ::GetFileAttributesW(core_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        core_path = dir.wstring() + L"\\_nvngx.dll";
    }
    if (::GetFileAttributesW(core_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        core_path = core_dir + L"\\nvngx.dll";
    }
    if (::GetFileAttributesW(core_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        detail = "NGX core (_nvngx.dll) not found";
        return false;
    }
    api_ = std::make_unique<Api>();
    api_->module = ::LoadLibraryExW(core_path.c_str(), nullptr,
                                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                        LOAD_LIBRARY_SEARCH_DEFAULT_DIRS |
                                        LOAD_LIBRARY_SEARCH_USER_DIRS);
    if (!api_->module) {
        detail = "cannot load the NGX core (error " +
                 std::to_string(::GetLastError()) + ")";
        return false;
    }
    api_->init = reinterpret_cast<InitFn>(
        ::GetProcAddress(api_->module, "NVSDK_NGX_D3D12_Init"));
    api_->init_project = reinterpret_cast<InitProjectFn>(
        ::GetProcAddress(api_->module, "NVSDK_NGX_D3D12_Init_with_ProjectID"));
    api_->get_cap = reinterpret_cast<GetCapFn>(
        ::GetProcAddress(api_->module, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
    api_->create = reinterpret_cast<CreateFn>(
        ::GetProcAddress(api_->module, "NVSDK_NGX_D3D12_CreateFeature"));
    api_->evaluate = reinterpret_cast<EvalFn>(
        ::GetProcAddress(api_->module, "NVSDK_NGX_D3D12_EvaluateFeature"));
    api_->release = reinterpret_cast<ReleaseFn>(
        ::GetProcAddress(api_->module, "NVSDK_NGX_D3D12_ReleaseFeature"));
    if (!api_->init || !api_->get_cap || !api_->create || !api_->evaluate) {
        detail = "nvngx_dlssg.dll is missing NGX exports";
        return false;
    }
    if (!EnsureCore(detail)) {
        // The NGX core can report OutOfDate for a few hundred milliseconds
        // after a driver/session transition. Retry before giving up.
        bool ok = false;
        for (int attempt = 0; attempt < 3 && !ok; ++attempt) {
            ::Sleep(200);
            ok = EnsureCore(detail);
        }
        if (!ok) {
            return false;
        }
    }
    if (!CreateResources(detail)) {
        return false;
    }
    if (!CreateFeature(detail)) {
        // Same transient window as Init; one retry is enough.
        ::Sleep(150);
        if (!CreateFeature(detail)) {
            return false;
        }
    }
    of_ = std::make_unique<NvOf>();
    std::string of_detail;
    if (!of_->Start(device12_.Get(), queue_.Get(), width_, height_, of_detail)) {
        std::fprintf(stderr, "[dlssg] NVOFA unavailable (%s); zero motion\n",
                     of_detail.c_str());
        of_.reset();
        of_failed_ = true;
    }
    if (std::getenv("VEYLA_NVOF") == nullptr) {
        // The driver's D3D12 optical-flow command list still fails to Close on
        // this runtime. Keep it opt-in for development; the global estimate is
        // the production fallback.
        of_.reset();
        of_failed_ = true;
    } else {
        std::fprintf(stderr, "[nvof] enabled by VEYLA_NVOF\n");
    }
    motion_source_ = motion_.Get();
    feature_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ready_ = true;
    frames_.clear();
    status_ = "DLSS-G ready";
    std::fprintf(stderr, "[dlssg] native %dx%d %dx, generated %d, max %d\n", width_, height_,
                 multiplier_, generated_, max_generated_);
    return true;
}

bool NvDlssFg::EnsureDevice(std::string& detail) {
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
    if (FAILED(device_.As(&dxgi))) {
        detail = "cannot resolve the D3D11 adapter for DLSS-G";
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    dxgi->GetAdapter(&adapter);
    if (adapter) {
        DXGI_ADAPTER_DESC desc{};
        adapter->GetDesc(&desc);
        std::fprintf(stderr, "[dlssg] adapter: %ls (vendor 0x%04X)\n", desc.Description,
                     desc.VendorId);
    }
    HRESULT created = E_FAIL;
    // NGX is already initialized by DLSS SR on one D3D12 device. Reuse that
    // exact device: NGX rejects a second Init with a different device.
    ID3D12Device* existing =
        shared_device12_ ? shared_device12_ : NgxInitializedDevice();
    if (existing) {
        device12_ = existing;
        created = S_OK;
    } else if (adapter) {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_1,
                                            D3D_FEATURE_LEVEL_12_0,
                                            D3D_FEATURE_LEVEL_11_0};
        for (const auto level : levels) {
            created = ::D3D12CreateDevice(adapter.Get(), level, IID_PPV_ARGS(&device12_));
            if (SUCCEEDED(created)) {
                break;
            }
        }
    }
    if (FAILED(created) || !device12_) {
        detail = "D3D12CreateDevice failed for DLSS-G";
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC q{};
    q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    q.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    if (FAILED(device12_->CreateCommandQueue(&q, IID_PPV_ARGS(&queue_))) ||
        FAILED(device12_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(&allocator_))) ||
        FAILED(device12_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            allocator_.Get(), nullptr,
                                            IID_PPV_ARGS(&list_))) ||
        FAILED(device12_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
        detail = "DLSS-G command objects failed";
        return false;
    }
    list_->Close();
    fence_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fence_event_) {
        detail = "DLSS-G fence event failed";
        return false;
    }
    return true;
}

bool NvDlssFg::EnsureCore(std::string& detail) {
    NVSDK_NGX_FeatureCommonInfo common{};
    const wchar_t* paths[1] = {feature_dir_.c_str()};
    common.PathListInfo.Path = paths;
    common.PathListInfo.Length = 1;
    if (std::getenv("VEYLA_NGX_LOG") != nullptr) {
        common.LoggingInfo.LoggingCallback = &NgxLogCallback;
        common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_VERBOSE;
        common.LoggingInfo.DisableOtherLoggingSinks = false;
    }
    const std::wstring app_dir = ExeDirectory();
    NVSDK_NGX_Result result = NVSDK_NGX_Result_Fail;
    const bool already_initialized = NgxInitialized();
    if (!already_initialized) {
        if (api_->init_project) {
            result = api_->init_project(
                "veyla", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "3.0", app_dir.c_str(),
                device12_.Get(), &common, NVSDK_NGX_Version_API);
            if (NVSDK_NGX_FAILED(result)) {
                std::fprintf(stderr, "[dlssg] Init_with_ProjectID 0x%X, trying Init\n",
                             static_cast<unsigned>(result));
            }
        }
        if (NVSDK_NGX_FAILED(result)) {
            result = api_->init(kAppId, app_dir.c_str(), device12_.Get(), &common,
                                NVSDK_NGX_Version_API);
        }
        if (NVSDK_NGX_FAILED(result)) {
            detail = "NGX Init for DLSS-G failed (0x" + std::to_string(result) + ")";
            return false;
        }
        MarkNgxInitialized(device12_.Get());
    }
    NVSDK_NGX_Parameter* params = nullptr;
    if (NVSDK_NGX_FAILED(api_->get_cap(&params)) || !params) {
        detail = "NGX capability parameters failed";
        return false;
    }
    parameters_ = params;
    unsigned available = 0;
    params->Get("FrameGeneration.Available", &available);
    unsigned max_generated = 1;
    params->Get("DLSSG.MultiFrameCountMax", &max_generated);
    if (!available) {
        detail = "NVIDIA DLSS-G is not available on this GPU/driver";
        return false;
    }
    if (official_only_) {
        // The requested proxy was not accepted. Keep the signed NVIDIA 2x
        // contract and report max=2, even if a stale proxy advertised more.
        max_generated_ = 1;
        multiplier_ = 2;
        generated_ = 1;
        return true;
    }
    max_generated_ = std::max(1u, max_generated);
    generated_ = std::clamp(multiplier_ - 1, 1, max_generated_);
    if (generated_ != multiplier_ - 1) {
        std::fprintf(stderr, "[dlssg] multiplier %d clamped to %dx by the driver\n",
                     multiplier_, generated_ + 1);
        multiplier_ = generated_ + 1;
    }
    return true;
}

bool NvDlssFg::CreateResources(std::string& detail) {
    auto texture = [&](DXGI_FORMAT format, int width, int height,
                       D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags,
                       Microsoft::WRL::ComPtr<ID3D12Resource>& out) -> bool {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = static_cast<UINT64>(width);
        desc.Height = static_cast<UINT>(height);
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = flags;
        return SUCCEEDED(device12_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
                                                            &desc, state, nullptr,
                                                            IID_PPV_ARGS(&out)));
    };
    if (!texture(DXGI_FORMAT_R8G8B8A8_UNORM, width_, height_,
                 D3D12_RESOURCE_STATE_COMMON,
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, input_) ||
        !texture(DXGI_FORMAT_R8G8B8A8_UNORM, width_, height_,
                 D3D12_RESOURCE_STATE_COMMON,
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, previous_input_)) {
        detail = "DLSS-G input texture failed";
        return false;
    }
    const UINT row = (static_cast<UINT>(width_) * 4u + 255u) & ~255u;
    D3D12_HEAP_PROPERTIES up{};
    up.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC ub{};
    ub.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    ub.Width = static_cast<UINT64>(row) * static_cast<UINT>(height_);
    ub.Height = 1;
    ub.DepthOrArraySize = 1;
    ub.MipLevels = 1;
    ub.Format = DXGI_FORMAT_UNKNOWN;
    ub.SampleDesc.Count = 1;
    ub.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device12_->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ub,
                                                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&upload_)))) {
        detail = "DLSS-G upload buffer failed";
        return false;
    }
    upload_->Map(0, nullptr, reinterpret_cast<void**>(&upload_ptr_));

    if (!texture(DXGI_FORMAT_R32_FLOAT, width_, height_,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, depth_) ||
        !texture(DXGI_FORMAT_R16G16_FLOAT, width_, height_,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, motion_) ||
        !texture(DXGI_FORMAT_R16G16_FLOAT, width_, height_,
                 D3D12_RESOURCE_STATE_COMMON,
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, motion_of_)) {
        detail = "DLSS-G guide textures failed";
        return false;
    }
    // Persistent UAV for the per-frame global motion fill.
    D3D12_DESCRIPTOR_HEAP_DESC motion_heap{};
    motion_heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    motion_heap.NumDescriptors = 1;
    motion_heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device12_->CreateDescriptorHeap(&motion_heap,
                                               IID_PPV_ARGS(&motion_heap_)))) {
        detail = "DLSS-G motion descriptor heap failed";
        return false;
    }
    motion_cpu_ = motion_heap_->GetCPUDescriptorHandleForHeapStart();
    motion_gpu_ = motion_heap_->GetGPUDescriptorHandleForHeapStart();
    D3D12_UNORDERED_ACCESS_VIEW_DESC motion_uav{};
    motion_uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    motion_uav.Format = DXGI_FORMAT_R16G16_FLOAT;
    device12_->CreateUnorderedAccessView(motion_.Get(), nullptr, &motion_uav, motion_cpu_);

    auto output = [&](Microsoft::WRL::ComPtr<ID3D12Resource>& tex, HANDLE& handle) -> bool {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = static_cast<UINT64>(width_);
        desc.Height = static_cast<UINT>(height_);
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device12_->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(&tex)))) {
            return false;
        }
        return SUCCEEDED(device12_->CreateSharedHandle(tex.Get(), nullptr, GENERIC_ALL,
                                                       nullptr, &handle));
    };
    for (int set = 0; set < kOutputSets; ++set) {
        if (!output(real_[set], real_handle_[set])) {
            detail = "DLSS-G real output failed";
            return false;
        }
        generated_tex_[set].resize(max_generated_);
        generated_handles_[set].resize(max_generated_, nullptr);
        for (int i = 0; i < max_generated_; ++i) {
            if (!output(generated_tex_[set][i], generated_handles_[set][i])) {
                detail = "DLSS-G generated output failed";
                return false;
            }
        }
    }
    return ClearGuides(detail);
}

bool NvDlssFg::ClearGuides(std::string& detail) {
    if (FAILED(allocator_->Reset()) || FAILED(list_->Reset(allocator_.Get(), nullptr))) {
        detail = "DLSS-G guide reset failed";
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = 2;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dh;
    if (FAILED(device12_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&dh)))) {
        detail = "DLSS-G guide descriptor heap failed";
        return false;
    }
    const UINT inc = device12_->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = dh->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = dh->GetGPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE cpu2 = cpu;
    cpu2.ptr += inc;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu2 = gpu;
    gpu2.ptr += inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    device12_->CreateUnorderedAccessView(depth_.Get(), nullptr, &uav, cpu);
    uav.Format = DXGI_FORMAT_R16G16_FLOAT;
    device12_->CreateUnorderedAccessView(motion_.Get(), nullptr, &uav, cpu2);
    ID3D12DescriptorHeap* heaps[] = {dh.Get()};
    list_->SetDescriptorHeaps(1, heaps);
    const float zero[4] = {0, 0, 0, 0};
    const float far_depth[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    list_->ClearUnorderedAccessViewFloat(gpu, cpu, depth_.Get(), far_depth, 0, nullptr);
    list_->ClearUnorderedAccessViewFloat(gpu2, cpu2, motion_.Get(), zero, 0, nullptr);
    D3D12_RESOURCE_BARRIER barriers[2]{};
    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Transition.pResource = depth_.Get();
    barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[1].Transition.pResource = motion_.Get();
    barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    list_->ResourceBarrier(2, barriers);
    return Submit(detail) && Wait(detail);
}

bool NvDlssFg::CreateFeature(std::string& detail) {
    if (FAILED(allocator_->Reset()) || FAILED(list_->Reset(allocator_.Get(), nullptr))) {
        detail = "DLSS-G feature list reset failed";
        return false;
    }
    auto* params = static_cast<NVSDK_NGX_Parameter*>(parameters_);
    params->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    params->Set(NVSDK_NGX_Parameter_Width, static_cast<unsigned>(width_));
    params->Set(NVSDK_NGX_Parameter_Height, static_cast<unsigned>(height_));
    params->Set("DLSSG.BackbufferFormat",
                static_cast<unsigned>(DXGI_FORMAT_R8G8B8A8_UNORM));
    params->Set("DLSSG.InternalWidth", 0u);
    params->Set("DLSSG.InternalHeight", 0u);
    params->Set("DLSSG.DynamicResolution", 0u);
    params->Set("DLSSG.MustCallEval", 1u);
    params->Set("DLSSG.NumFrames", 1);
    params->Set("DLSSG.MultiFrameCount", static_cast<unsigned>(generated_));
    // Tell 310.9 which resource slots this offscreen path really provides.
    // The validator rejects a feature whose UIAlpha / distortion / no-warp
    // slots are neither present nor declared "never provided".
    params->Set("DLSSG.ResourceAlwaysProvidedFlags", 0x30Fu);
    params->Set("DLSSG.ResourceNeverProvidedFlags", 0x4F0u);
    // Undocumented but required for the offscreen (recording) path: without
    // these two the feature is created and evaluated but writes no pixels.
    params->Set("Enable.OFA", 1u);
    params->Set("DLSSG.EnableInterp", 1u);
    params->Set("DLSSG.OrthoProjection", 0u);
    params->Set("DLSSG.CameraPinholeOffsetX", 0.0f);
    params->Set("DLSSG.CameraPinholeOffsetY", 0.0f);
    NVSDK_NGX_Handle* feature = nullptr;
    const NVSDK_NGX_Result result =
        api_->create(list_.Get(), NVSDK_NGX_Feature_FrameGeneration, params, &feature);
    const HRESULT close = list_->Close();
    (void)close;
    if (NVSDK_NGX_FAILED(result) || !feature) {
        detail = "DLSS-G CreateFeature failed (0x" + std::to_string(result) + ")";
        return false;
    }
    feature_ = feature;
    session_reset_ = true;
    NgxFeatureCreated("dlssg");
    return true;
}

bool NvDlssFg::Process(const std::uint8_t* rgba, int width, int height, bool reset,
                       std::string& detail) {
    if (!ready_ || !rgba || width != width_ || height != height_) {
        detail = "DLSS-G is not initialized for this frame size";
        return false;
    }
    if (!Wait(detail)) {
        return false;
    }
    // The two completed inputs are in the slots that the next upload is not
    // about to touch. One frame of motion age is a better guide than zero.
    if (frames_fed_ >= 2 && of_) {
        ID3D12Resource* const completed =
            input_slot_ == 0 ? previous_input_.Get() : input_.Get();
        ID3D12Resource* const older =
            input_slot_ == 0 ? input_.Get() : previous_input_.Get();
        if (of_->Execute(completed, older, motion_of_.Get(), detail)) {
            motion_source_ = motion_of_.Get();
            static bool logged_ok = false;
            if (!logged_ok) {
                logged_ok = true;
                std::fprintf(stderr, "[nvof] execute ok %.2f ms\n", of_->last_ms());
            }
        } else {
            static bool logged = false;
            if (!logged) {
                logged = true;
                std::fprintf(stderr, "[dlssg] NVOFA execute failed: %s\n",
                             detail.c_str());
            }
            motion_source_ = motion_.Get();
        }
    } else {
        motion_source_ = motion_.Get();
    }
    if (FAILED(allocator_->Reset()) || FAILED(list_->Reset(allocator_.Get(), nullptr))) {
        detail = "DLSS-G command reset failed";
        return false;
    }
    const double started = NowMs();
    ID3D12Resource* const current =
        input_slot_ == 0 ? input_.Get() : previous_input_.Get();
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = current;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    list_->ResourceBarrier(1, &barrier);
    const UINT row = static_cast<UINT>(width) * 4u;
    const UINT pitch = (row + 255u) & ~255u;
    for (int y = 0; y < height; ++y) {
        std::memcpy(upload_ptr_ + static_cast<std::size_t>(pitch) * y,
                    rgba + static_cast<std::size_t>(row) * y, row);
    }
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = current;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = upload_.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    src.PlacedFootprint.Footprint.Width = static_cast<UINT>(width);
    src.PlacedFootprint.Footprint.Height = static_cast<UINT>(height);
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = pitch;
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    list_->ResourceBarrier(1, &barrier);
    eval_input_ = current;
    if (!Evaluate(reset || session_reset_, detail)) {
        return false;
    }
    session_reset_ = false;
    session_suspended_ = false;
    input_slot_ ^= 1;
    have_previous_ = true;
    ++frames_fed_;
    last_ms_ = NowMs() - started;
    return true;
}

bool NvDlssFg::ProcessShared(HANDLE shared, int width, int height, bool reset,
                             std::string& detail) {
    if (!ready_ || !shared || width != width_ || height != height_) {
        detail = "DLSS-G shared input is not initialized for this frame size";
        return false;
    }
    const bool enabled = brp::diag::FrameDiagEnabled();
    const long long total_start = enabled ? brp::diag::QpcNow() : 0;
    const long long wait_start = enabled ? brp::diag::QpcNow() : 0;
    if (!Wait(detail)) {
        if (enabled) {
            diag_.process_fail++;
        }
        return false;
    }
    if (enabled) {
        const double wait_ms = brp::diag::QpcDeltaMs(wait_start, brp::diag::QpcNow());
        diag_.last_entry_wait_ms = wait_ms;
        diag_.entry_wait.Add(wait_ms);
    }
    ID3D12Resource* input = nullptr;
    for (auto& entry : shared_inputs_) {
        if (entry.handle == shared) {
            input = entry.resource.Get();
            break;
        }
    }
    if (!input) {
        // Keep the last few SR slots; the producer rotates two textures.
        if (shared_inputs_.size() >= 4) {
            shared_inputs_.erase(shared_inputs_.begin());
        }
        SharedInput entry;
        entry.handle = shared;
        if (FAILED(device12_->OpenSharedHandle(shared, IID_PPV_ARGS(&entry.resource)))) {
            detail = "DLSS-G cannot open the shared SR output";
            return false;
        }
        input = entry.resource.Get();
        shared_inputs_.push_back(std::move(entry));
    }
    motion_source_ = motion_.Get();
    if (frames_fed_ >= 2 && of_ && previous_shared_input_ &&
        previous_shared_input_.Get() != input) {
        if (of_->Execute(input, previous_shared_input_.Get(), motion_of_.Get(), detail)) {
            motion_source_ = motion_of_.Get();
            if (enabled) {
                diag_.last_ofa_ms = of_->last_ms();
                diag_.ofa.Add(of_->last_ms());
            }
            static bool logged_ok = false;
            if (!logged_ok) {
                logged_ok = true;
                std::fprintf(stderr, "[nvof] shared execute ok %.2f ms\n",
                             of_->last_ms());
            }
        } else {
            static bool logged_fail = false;
            if (!logged_fail) {
                logged_fail = true;
                std::fprintf(stderr, "[dlssg] NVOFA shared execute failed: %s\n",
                             detail.c_str());
            }
            motion_source_ = motion_.Get();
            of_.reset();
            of_failed_ = true;
        }
    }
    previous_shared_input_ = input;
    if (FAILED(allocator_->Reset()) || FAILED(list_->Reset(allocator_.Get(), nullptr))) {
        detail = "DLSS-G shared command reset failed";
        return false;
    }
    const double started = NowMs();
    eval_input_ = input;
    if (!Evaluate(reset || session_reset_, detail)) {
        if (enabled) {
            diag_.process_fail++;
        }
        return false;
    }
    session_reset_ = false;
    session_suspended_ = false;
    ++frames_fed_;
    last_ms_ = NowMs() - started;
    if (enabled) {
        const double total_ms = brp::diag::QpcDeltaMs(total_start, brp::diag::QpcNow());
        diag_.process_calls++;
        diag_.generated_frames += static_cast<std::uint64_t>(generated_);
        diag_.last_process_ms = total_ms;
        diag_.process_total.Add(total_ms);
    }
    return true;
}

bool NvDlssFg::ProcessTexture(ID3D12Resource* color, int width, int height, bool reset,
                              std::string& detail) {
    (void)color;
    (void)width;
    (void)height;
    (void)reset;
    detail = "DLSS-G texture input is not implemented yet";
    return false;
}

HANDLE NvDlssFg::output_handle(int set, int index) const {
    if (set < 0 || set >= kOutputSets || index < 0) {
        return nullptr;
    }
    if (index == 0) {
        return real_handle_[set];
    }
    const int generated_index = index - 1;
    if (generated_index >= static_cast<int>(generated_handles_[set].size())) {
        return nullptr;
    }
    return generated_handles_[set][static_cast<std::size_t>(generated_index)];
}

int NvDlssFg::output_count(int set) const {
    if (set < 0 || set >= kOutputSets) {
        return 0;
    }
    return 1 + static_cast<int>(generated_handles_[set].size());
}

bool NvDlssFg::Evaluate(bool reset, std::string& detail) {
    const bool enabled = brp::diag::FrameDiagEnabled();
    const int set = output_set_;
    auto& real_out = real_[set];
    auto& gen_tex = generated_tex_[set];
    auto& gen_handles = generated_handles_[set];
    D3D12_RESOURCE_BARRIER barriers[8]{};
    UINT count = 0;
    auto add = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                   D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER& b = barriers[count++];
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = resource;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
    };
    add(real_out.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    for (int i = 0; i < generated_; ++i) {
        add(gen_tex[i].Get(), D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    add(eval_input_, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (motion_source_ && motion_source_ != motion_.Get()) {
        add(motion_source_, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    list_->ResourceBarrier(count, barriers);

    // Fill the whole motion field with the estimated global shift. ClearUAV
    // writes every texel, which is exactly a constant screen-space motion.
    const bool global_motion =
        motion_source_ == nullptr || motion_source_ == motion_.Get();
    if (global_motion && motion_heap_) {
        D3D12_RESOURCE_BARRIER motion_barrier{};
        motion_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        motion_barrier.Transition.pResource = motion_.Get();
        motion_barrier.Transition.Subresource =
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        motion_barrier.Transition.StateBefore =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        motion_barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        list_->ResourceBarrier(1, &motion_barrier);
        const float shift[4] = {motion_x_, motion_y_, 0.0f, 0.0f};
        list_->ClearUnorderedAccessViewFloat(motion_gpu_, motion_cpu_, motion_.Get(),
                                              shift, 0, nullptr);
        std::swap(motion_barrier.Transition.StateBefore,
                  motion_barrier.Transition.StateAfter);
        list_->ResourceBarrier(1, &motion_barrier);
    }

    auto* params = static_cast<NVSDK_NGX_Parameter*>(parameters_);
    params->Set("DLSSG.CmdQueue", static_cast<void*>(queue_.Get()));
    params->Set("DLSSG.CmdAlloc", static_cast<void*>(allocator_.Get()));
    params->Set("DLSSG.FenceEvent", static_cast<void*>(feature_event_));
    // Temporal history key: without a changing frame id the runtime treats
    // every call as the first frame and cannot interpolate.
    params->Set("DLSSG.BackbufferFrameID",
                reinterpret_cast<void*>(static_cast<uintptr_t>(++frame_id_)));
    params->Set("DLSSG.HUDLess", eval_input_);
    params->Set("DLSSG.Backbuffer", eval_input_);
    params->Set("DLSSG.BackbufferSubrectBaseX", 0u);
    params->Set("DLSSG.BackbufferSubrectBaseY", 0u);
    params->Set("DLSSG.BackbufferSubrectWidth", static_cast<unsigned>(width_));
    params->Set("DLSSG.BackbufferSubrectHeight", static_cast<unsigned>(height_));
    params->Set("DLSSG.InputBackbufferSubrectBaseX", 0u);
    params->Set("DLSSG.InputBackbufferSubrectBaseY", 0u);
    params->Set("DLSSG.InputBackbufferSubrectWidth", static_cast<unsigned>(width_));
    params->Set("DLSSG.InputBackbufferSubrectHeight", static_cast<unsigned>(height_));
    params->Set("DLSSG.ResourceAlwaysProvidedFlags", 0x30Fu);
    params->Set("DLSSG.ResourceNeverProvidedFlags", 0x4F0u);
    params->Set("DLSSG.MVecs", motion_source_ ? motion_source_ : motion_.Get());
    params->Set("DLSSG.Depth", depth_.Get());
    params->Set("DLSSG.OutputReal", real_out.Get());
    params->Set("DLSSG.OutputRealSubrectBaseX", 0u);
    params->Set("DLSSG.OutputRealSubrectBaseY", 0u);
    params->Set("DLSSG.OutputRealSubrectWidth", static_cast<unsigned>(width_));
    params->Set("DLSSG.OutputRealSubrectHeight", static_cast<unsigned>(height_));
    // A reset has no previous frame, so the runtime must see count/index 1
    // even when the multiplier is 4x-6x. Driving it with the pair's count
    // poisons the history (the next intervals come back out of phase).
    const int evaluate_count = reset ? 1 : generated_;
    params->Set("DLSSG.MultiFrameCount", static_cast<unsigned>(evaluate_count));
    params->Set("DLSSG.Reset", reset ? 1u : 0u);
    params->Set("DLSSG.IsRecording", 1u);
    params->Set("DLSSG.MustCallEval", 1u);
    params->Set("DLSSG.NumFrames", 1);
    params->Set("DLSSG.CameraMotionIncluded", 0u);
    params->Set("DLSSG.ColorBuffersHDR", 0u);
    params->Set("DLSSG.DepthInverted", 0u);
    params->Set("DLSSG.OrthoProjection", 0u);
    params->Set("DLSSG.CameraPinholeOffsetX", 0.0f);
    params->Set("DLSSG.CameraPinholeOffsetY", 0.0f);
    params->Set("DLSSG.UI", static_cast<ID3D12Resource*>(nullptr));
    params->Set("DLSSG.UIAlpha", static_cast<ID3D12Resource*>(nullptr));
    params->Set("DLSSG.MvecDilated", 0u);
    // The shell repeats the real frame when the estimate is unreliable; the
    // flag also asks the runtime not to warp a generated frame if one is used.
    params->Set("DLSSG.OutputDisableInterpolation", interpolation_ok_ ? 0u : 1u);
    params->Set("DLSSG.NotRenderingGameFrames", 0u);
    params->Set("DLSSG.DynamicResolution", 0u);
    // Global motion is expressed in pixels; tell the runtime the scale.
    params->Set("DLSSG.MvecScaleX", static_cast<float>(width_));
    params->Set("DLSSG.MvecScaleY", static_cast<float>(height_));
    params->Set("DLSSG.MVecsSubrectBaseX", 0u);
    params->Set("DLSSG.MVecsSubrectBaseY", 0u);
    params->Set("DLSSG.MVecsSubrectWidth", static_cast<unsigned>(width_));
    params->Set("DLSSG.MVecsSubrectHeight", static_cast<unsigned>(height_));
    params->Set("DLSSG.DepthSubrectBaseX", 0u);
    params->Set("DLSSG.DepthSubrectBaseY", 0u);
    params->Set("DLSSG.DepthSubrectWidth", static_cast<unsigned>(width_));
    params->Set("DLSSG.DepthSubrectHeight", static_cast<unsigned>(height_));
    params->Set("DLSSG.HUDLessSubrectBaseX", 0u);
    params->Set("DLSSG.HUDLessSubrectBaseY", 0u);
    params->Set("DLSSG.HUDLessSubrectWidth", static_cast<unsigned>(width_));
    params->Set("DLSSG.HUDLessSubrectHeight", static_cast<unsigned>(height_));
    params->Set("DLSSG.CameraNear", 0.1f);
    params->Set("DLSSG.CameraFar", 1000.0f);
    params->Set("DLSSG.CameraFOV", 1.0f);
    params->Set("DLSSG.CameraAspectRatio",
                static_cast<float>(width_) / static_cast<float>(height_));
    params->Set("DLSSG.CameraPosX", 0.0f);
    params->Set("DLSSG.CameraPosY", 0.0f);
    params->Set("DLSSG.CameraPosZ", 0.0f);
    params->Set("DLSSG.CameraRightX", 1.0f);
    params->Set("DLSSG.CameraRightY", 0.0f);
    params->Set("DLSSG.CameraRightZ", 0.0f);
    params->Set("DLSSG.CameraUpX", 0.0f);
    params->Set("DLSSG.CameraUpY", 1.0f);
    params->Set("DLSSG.CameraUpZ", 0.0f);
    // The 310.x runtime exposes CameraFwd*, not CameraForward*.
    params->Set("DLSSG.CameraFwdX", 0.0f);
    params->Set("DLSSG.CameraFwdY", 0.0f);
    params->Set("DLSSG.CameraFwdZ", 1.0f);
    params->Set("DLSSG.JitterOffsetX", 0.0f);
    params->Set("DLSSG.JitterOffsetY", 0.0f);
    // 310.9 validates the camera matrices even when the caller supplies
    // screen-space motion. Identity means "no camera transform"; OFA still
    // estimates the field, and without these pointers Evaluate returns
    // MissingInput before a single kernel runs.
    static const float kIdentityMatrix[16] = {
        1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    params->Set("DLSSG.ClipToPrevClip",
                static_cast<void*>(const_cast<float*>(kIdentityMatrix)));
    params->Set("DLSSG.PrevClipToClip",
                static_cast<void*>(const_cast<float*>(kIdentityMatrix)));
    params->Set("DLSSG.CameraViewToClip",
                static_cast<void*>(const_cast<float*>(kIdentityMatrix)));
    params->Set("DLSSG.ClipToCameraView",
                static_cast<void*>(const_cast<float*>(kIdentityMatrix)));
    params->Set("DLSSG.ClipToLensClip",
                static_cast<void*>(const_cast<float*>(kIdentityMatrix)));
    params->Set(NVSDK_NGX_Parameter_Width, static_cast<unsigned>(width_));
    params->Set(NVSDK_NGX_Parameter_Height, static_cast<unsigned>(height_));

    const long long evaluate_start = enabled ? brp::diag::QpcNow() : 0;
    for (int i = 0; i < evaluate_count; ++i) {
        params->Set("DLSSG.OutputInterpolated", gen_tex[i].Get());
        params->Set("DLSSG.OutputInterpolatedSubrectBaseX", 0u);
        params->Set("DLSSG.OutputInterpolatedSubrectBaseY", 0u);
        params->Set("DLSSG.OutputInterpolatedSubrectWidth",
                    static_cast<unsigned>(width_));
        params->Set("DLSSG.OutputInterpolatedSubrectHeight",
                    static_cast<unsigned>(height_));
        params->Set("DLSSG.MultiFrameIndex", static_cast<unsigned>(i + 1));
        const NVSDK_NGX_Result result =
            api_->evaluate(list_.Get(), static_cast<NVSDK_NGX_Handle*>(feature_), params,
                           nullptr);
        if (NVSDK_NGX_FAILED(result)) {
            detail = "DLSS-G EvaluateFeature failed (0x" + std::to_string(result) + ")";
            return false;
        }
    }
    if (enabled) {
        const double evaluate_ms = brp::diag::QpcDeltaMs(
            evaluate_start, brp::diag::QpcNow());
        diag_.last_evaluate_ms = evaluate_ms;
        diag_.evaluate.Add(evaluate_ms);
    }
    // The offscreen mode can leave OutputReal empty; the real frame is the
    // current color frame, so copy it explicitly. This is also what makes the
    // first frame visible before any interpolation exists.
    //
    // feature_event_ is signalled by the app's own fence after the submit, not
    // by the runtime: waiting on it here blocked every frame for 50 ms.

    for (UINT i = 0; i < count; ++i) {
        std::swap(barriers[i].Transition.StateBefore,
                  barriers[i].Transition.StateAfter);
    }
    list_->ResourceBarrier(count, barriers);
    D3D12_RESOURCE_BARRIER copy_barriers[4]{};
    copy_barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    copy_barriers[0].Transition.pResource = real_out.Get();
    copy_barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    copy_barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    copy_barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    copy_barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    copy_barriers[1].Transition.pResource = eval_input_;
    copy_barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    copy_barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    copy_barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list_->ResourceBarrier(2, copy_barriers);
    list_->CopyResource(real_out.Get(), eval_input_);
    copy_barriers[2] = copy_barriers[0];
    copy_barriers[2].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    copy_barriers[2].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    copy_barriers[3] = copy_barriers[1];
    copy_barriers[3].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    copy_barriers[3].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    list_->ResourceBarrier(2, copy_barriers + 2);
    if (!Submit(detail) || !Wait(detail)) {
        return false;
    }
    frames_.clear();
    last_set_ = set;
    frames_.push_back({real_handle_[set], false, set});
    if (!reset) {
        for (int i = 0; i < generated_; ++i) {
            frames_.push_back({gen_handles[i], true, set});
        }
    }
    if (capture_remaining_ > 0) {
        CaptureFrames(set, frame_id_);
    }
    output_set_ = (set + 1) % kOutputSets;
    status_ = "generating";
    return true;
}

void NvDlssFg::CaptureFrames(int set, std::uint64_t frame_id) {
    if (capture_remaining_ <= 0 || capture_dir_.empty() || !device12_ ||
        !allocator_ || !list_ || !queue_ || !fence_ || !fence_event_) {
        return;
    }
    const int cw = std::min(320, width_);
    const int ch = std::min(180, height_);
    if (cw <= 0 || ch <= 0) {
        return;
    }
    struct Output {
        ID3D12Resource* resource = nullptr;
        int generated = 0;
        int slot = 0;
    };
    std::vector<Output> outputs;
    outputs.reserve(static_cast<std::size_t>(generated_) + 1);
    // Presentation order: the generated frames come first, the real frame last.
    for (int i = 1; i <= generated_; ++i) {
        outputs.push_back({generated_tex_[set][static_cast<std::size_t>(i - 1)].Get(),
                           i, i});
    }
    outputs.push_back({real_[set].Get(), 0, 0});
    const int take = std::min(static_cast<int>(outputs.size()), capture_remaining_);
    if (take <= 0) {
        capture_remaining_ = 0;
        return;
    }
    const UINT pitch = (static_cast<UINT>(cw) * 4u + 255u) & ~255u;
    const UINT64 image_bytes = static_cast<UINT64>(pitch) * static_cast<UINT>(ch);
    const UINT64 aligned = (image_bytes + 511u) & ~511u;
    const UINT64 total = aligned * static_cast<UINT64>(take);
    D3D12_RESOURCE_DESC have =
        capture_readback_ ? capture_readback_->GetDesc() : D3D12_RESOURCE_DESC{};
    if (!capture_readback_ || have.Width < total) {
        capture_readback_.Reset();
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = total;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device12_->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(&capture_readback_)))) {
            capture_remaining_ = 0;
            return;
        }
    }
    if (FAILED(allocator_->Reset()) || FAILED(list_->Reset(allocator_.Get(), nullptr))) {
        return;
    }
    D3D12_RESOURCE_BARRIER barriers[8]{};
    UINT barrier_count = 0;
    for (int i = 0; i < take; ++i) {
        ID3D12Resource* resource = outputs[static_cast<std::size_t>(i)].resource;
        if (!resource) {
            continue;
        }
        D3D12_RESOURCE_BARRIER& barrier = barriers[barrier_count++];
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    if (barrier_count) {
        list_->ResourceBarrier(barrier_count, barriers);
    }
    const int left = (width_ - cw) / 2;
    const int top = (height_ - ch) / 2;
    for (int i = 0; i < take; ++i) {
        D3D12_RESOURCE_BARRIER& barrier = barriers[i];
        if (!barrier.Transition.pResource) {
            continue;
        }
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = barrier.Transition.pResource;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = capture_readback_.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = aligned * static_cast<UINT64>(i);
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dst.PlacedFootprint.Footprint.Width = static_cast<UINT>(cw);
        dst.PlacedFootprint.Footprint.Height = static_cast<UINT>(ch);
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = pitch;
        D3D12_BOX box{static_cast<UINT>(left), static_cast<UINT>(top), 0,
                      static_cast<UINT>(left + cw), static_cast<UINT>(top + ch), 1};
        list_->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    for (UINT i = 0; i < barrier_count; ++i) {
        std::swap(barriers[i].Transition.StateBefore,
                  barriers[i].Transition.StateAfter);
    }
    if (barrier_count) {
        list_->ResourceBarrier(barrier_count, barriers);
    }
    std::string detail;
    if (!Submit(detail) || !Wait(detail)) {
        capture_remaining_ = 0;
        return;
    }
    D3D12_RANGE range{0, static_cast<SIZE_T>(total)};
    void* mapped = nullptr;
    if (FAILED(capture_readback_->Map(0, &range, &mapped)) || !mapped) {
        capture_remaining_ = 0;
        return;
    }
    std::ofstream meta(capture_dir_ + "/capture.jsonl", std::ios::app);
    std::vector<unsigned char> row(static_cast<std::size_t>(cw) * 3u);
    for (int i = 0; i < take; ++i) {
        const Output& out = outputs[static_cast<std::size_t>(i)];
        char name[64] = {};
        if (out.generated > 0) {
            std::snprintf(name, sizeof(name), "fg-%04d-g%d.ppm", capture_index_,
                          out.generated);
        } else {
            std::snprintf(name, sizeof(name), "fg-%04d-r.ppm", capture_index_);
        }
        const std::string path = capture_dir_ + "/" + name;
        std::ofstream file(path, std::ios::binary);
        if (file) {
            file << "P6\n" << cw << " " << ch << "\n255\n";
            const auto* base = static_cast<const unsigned char*>(mapped) +
                               static_cast<std::size_t>(aligned) * i;
            for (int y = 0; y < ch; ++y) {
                const unsigned char* in = base + static_cast<std::size_t>(pitch) * y;
                for (int x = 0; x < cw; ++x) {
                    row[static_cast<std::size_t>(x) * 3u + 0] = in[x * 4 + 0];
                    row[static_cast<std::size_t>(x) * 3u + 1] = in[x * 4 + 1];
                    row[static_cast<std::size_t>(x) * 3u + 2] = in[x * 4 + 2];
                }
                file.write(reinterpret_cast<const char*>(row.data()),
                           static_cast<std::streamsize>(row.size()));
            }
        }
        if (meta) {
            meta << "{\"seq\":" << capture_index_ << ",\"frame_id\":" << frame_id
                 << ",\"generated\":" << out.generated
                 << ",\"slot\":" << out.slot << ",\"set\":" << set
                 << ",\"process_ms\":" << last_ms_ << "}\n";
        }
        ++capture_index_;
        --capture_remaining_;
        if (capture_remaining_ <= 0) {
            break;
        }
    }
    capture_readback_->Unmap(0, nullptr);
}

bool NvDlssFg::Submit(std::string& detail) {
    const bool enabled = brp::diag::FrameDiagEnabled();
    const long long start = enabled ? brp::diag::QpcNow() : 0;
    const HRESULT close = list_->Close();
    if (FAILED(close)) {
        char text[96];
        std::snprintf(text, sizeof(text), "DLSS-G command close failed 0x%08lX",
                      static_cast<unsigned long>(close));
        detail = text;
        return false;
    }
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    submitted_ = ++fence_value_;
    if (FAILED(queue_->Signal(fence_.Get(), submitted_))) {
        detail = "DLSS-G queue signal failed";
        return false;
    }
    if (enabled) {
        const double submit_ms = brp::diag::QpcDeltaMs(start, brp::diag::QpcNow());
        diag_.last_submit_ms = submit_ms;
        diag_.submit.Add(submit_ms);
    }
    return true;
}

bool NvDlssFg::Wait(std::string& detail) {
    if (!submitted_ || !fence_event_) {
        return true;
    }
    const bool enabled = brp::diag::FrameDiagEnabled();
    const long long start = enabled ? brp::diag::QpcNow() : 0;
    bool waited = false;
    bool failed = false;
    if (fence_->GetCompletedValue() < submitted_) {
        waited = true;
        if (FAILED(fence_->SetEventOnCompletion(submitted_, fence_event_)) ||
            ::WaitForSingleObject(fence_event_, 5000) != WAIT_OBJECT_0) {
            detail = "DLSS-G fence timed out";
            failed = true;
        }
    }
    if (enabled) {
        const double wait_ms = brp::diag::QpcDeltaMs(start, brp::diag::QpcNow());
        diag_.fence_calls++;
        diag_.last_fence_wait_ms = wait_ms;
        diag_.fence_wait.Add(wait_ms);
        if (waited) {
            diag_.fence_waited++;
        }
        if (failed) {
            diag_.fence_timeouts++;
        }
    }
    return !failed;
}

void NvDlssFg::SuspendSession(bool keep_shared_inputs) {
    if (!ready_) {
        return;
    }
    std::string ignored;
    Wait(ignored);
    // The old stream's shared SR outputs are owned by the caller. When SR is
    // retained, its handles still name the same textures and the opened
    // wrappers stay valid; reopening them per reconnect only churns driver
    // resource metadata. Temporal history is reset either way.
    if (!keep_shared_inputs) {
        shared_inputs_.clear();
    }
    previous_shared_input_.Reset();
    previous_input_.Reset();
    motion_of_.Reset();
    motion_source_ = motion_.Get();
    frames_.clear();
    output_set_ = 0;
    last_set_ = 0;
    input_slot_ = 0;
    frames_fed_ = 0;
    have_previous_ = false;
    frame_id_ = 0;
    eval_input_ = nullptr;
    session_reset_ = true;
    session_suspended_ = true;
    diag_.Reset();
    status_ = "DLSS-G suspended (feature retained)";
}

void NvDlssFg::InvalidateSharedInputs() {
    // Called after DLSS SR is re-created: the producer closed its old NT
    // handles, and a recycled handle value must not alias the old texture.
    if (!ready_) {
        return;
    }
    std::string ignored;
    Wait(ignored);
    shared_inputs_.clear();
    previous_shared_input_.Reset();
    frames_.clear();
    input_slot_ = 0;
    frames_fed_ = 0;
    have_previous_ = false;
    session_reset_ = true;
    motion_source_ = motion_.Get();
}

std::uint64_t NvDlssFg::resource_bytes() const {
    if (width_ <= 0 || height_ <= 0) {
        return 0;
    }
    const std::uint64_t texel = static_cast<std::uint64_t>(width_) *
                                static_cast<std::uint64_t>(height_) * 4ull;
    std::uint64_t bytes = 0;
    // Inputs and guides.
    bytes += texel * (input_ ? 1ull : 0ull);
    bytes += texel * (previous_input_ ? 1ull : 0ull);
    bytes += texel * (upload_ ? 1ull : 0ull);
    bytes += static_cast<std::uint64_t>(width_) *
             static_cast<std::uint64_t>(height_) * 4ull * (depth_ ? 1ull : 0ull);
    bytes += static_cast<std::uint64_t>(width_) *
             static_cast<std::uint64_t>(height_) * 4ull * (motion_ ? 1ull : 0ull);
    bytes += static_cast<std::uint64_t>(width_) *
             static_cast<std::uint64_t>(height_) * 4ull * (motion_of_ ? 1ull : 0ull);
    // Output ring: real + generated for each set.
    for (int set = 0; set < kOutputSets; ++set) {
        if (real_[set]) {
            bytes += texel;
        }
        bytes += texel * static_cast<std::uint64_t>(generated_tex_[set].size());
    }
    bytes += texel * static_cast<std::uint64_t>(shared_inputs_.size());
    return bytes;
}

bool NvDlssFg::SetMultiplier(int multiplier, std::string& detail) {
    if (!feature_) {
        detail = "DLSS-G feature is not active";
        return false;
    }
    const int maximum = max_multiplier();
    if (multiplier < 2 || multiplier > maximum) {
        detail = "DLSS-G multiplier " + std::to_string(multiplier) +
                 " is outside the negotiated 2.." + std::to_string(maximum);
        return false;
    }
    requested_multiplier_ = multiplier;
    multiplier_ = multiplier;
    generated_ = std::clamp(multiplier - 1, 1, static_cast<int>(max_generated_));
    return true;
}

void NvDlssFg::Stop() {
    ready_ = false;
    // Evaluate() normally waits for its own submission, but Start()/Stop() can
    // be called around a failed or interrupted frame. Retire the fence before
    // releasing the feature and its shared output textures.
    {
        std::string ignored;
        Wait(ignored);
    }
    if (feature_ && api_ && api_->release) {
        api_->release(static_cast<NVSDK_NGX_Handle*>(feature_));
        NgxFeatureReleased("dlssg");
        feature_ = nullptr;
    }
    session_reset_ = true;
    session_suspended_ = false;
    if (fence_event_) {
        ::CloseHandle(fence_event_);
        fence_event_ = nullptr;
    }
    if (feature_event_) {
        ::CloseHandle(feature_event_);
        feature_event_ = nullptr;
    }
    for (int set = 0; set < kOutputSets; ++set) {
        for (HANDLE& handle : generated_handles_[set]) {
            if (handle) {
                ::CloseHandle(handle);
                handle = nullptr;
            }
        }
        if (real_handle_[set]) {
            ::CloseHandle(real_handle_[set]);
            real_handle_[set] = nullptr;
        }
        generated_handles_[set].clear();
        generated_tex_[set].clear();
        real_[set].Reset();
    }
    output_set_ = 0;
    motion_of_.Reset();
    motion_source_ = nullptr;
    shared_inputs_.clear();
    of_.reset();
    previous_input_.Reset();
    previous_shared_input_.Reset();
    motion_.Reset();
    depth_.Reset();
    upload_.Reset();
    input_.Reset();
    upload_ptr_ = nullptr;
    frames_.clear();
    input_ready_ = false;
    input_slot_ = 0;
    frames_fed_ = 0;
    frame_id_ = 0;
    have_previous_ = false;
    eval_input_ = nullptr;
    output_set_ = 0;
    last_set_ = 0;
    submitted_ = 0;
    parameters_ = nullptr;
    capture_remaining_ = 0;
    capture_index_ = 0;
    capture_readback_.Reset();
}

}  // namespace brp::media
