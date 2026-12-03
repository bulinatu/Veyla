#include "media/nv_dlss_sr.h"
#include "media/fg_proxy.h"
#include "media/ngx_state.h"

#include <dxgi.h>
#include <dxgi1_2.h>

#include <nvsdk_ngx.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace brp::media {
namespace {

constexpr unsigned long long kAppId = 0x0876232Cull;

// CompareObjectHandles is exported by kernelbase on Windows 10+, but not by
// every SDK import library. Resolve it once; fall back to handle equality on a
// system that cannot provide it (cache miss is always safe).
bool SameKernelObject(HANDLE a, HANDLE b) {
    using CompareFn = BOOL(WINAPI*)(HANDLE, HANDLE);
    static CompareFn compare = [] {
        HMODULE module = ::GetModuleHandleW(L"kernelbase.dll");
        return module ? reinterpret_cast<CompareFn>(
                            ::GetProcAddress(module, "CompareObjectHandles"))
                      : nullptr;
    }();
    if (compare) {
        return compare(a, b) != FALSE;
    }
    return a == b;
}

using InitFn = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*,
                                             NVSDK_NGX_Version);
using GetCapFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using CreateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                                                NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using EvalFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
                                              const NVSDK_NGX_Parameter*,
                                              PFN_NVSDK_NGX_ProgressCallback);
using ReleaseFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using DestroyParamsFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);

std::wstring ExeDirectory() {
    wchar_t path[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring text = path;
    const size_t slash = text.find_last_of(L"\\/");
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

double NowMs() {
    using clock = std::chrono::steady_clock;
    static const clock::time_point start = clock::now();
    return std::chrono::duration<double, std::milli>(clock::now() - start).count();
}

}  // namespace

struct NvDlssSr::Api {
    HMODULE core = nullptr;
    HMODULE feature_dll = nullptr;
    InitFn init = nullptr;
    GetCapFn get_cap = nullptr;
    CreateFn create = nullptr;
    EvalFn evaluate = nullptr;
    ReleaseFn release = nullptr;
    DestroyParamsFn destroy_params = nullptr;
};

NvDlssSr::NvDlssSr() = default;

NvDlssSr::~NvDlssSr() {
    Shutdown();
}

std::string NvDlssSr::ErrorText(int result) const {
    char text[64];
    std::snprintf(text, sizeof(text), "0x%08X", static_cast<unsigned>(result));
    return text;
}

bool NvDlssSr::LoadRuntime(const std::wstring& directory, std::string& detail) {
    if (runtime_loaded_) {
        return true;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::absolute(directory, ec);
    if (ec || !fs::exists(dir / L"nvngx_dlss.dll")) {
        detail = "nvngx_dlss.dll not found in " + dir.string();
        status_ = detail;
        return false;
    }

    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_USER_DIRS);
    ::AddDllDirectory(dir.c_str());

    api_ = std::make_unique<Api>();
    // Preload the feature DLL so the core finds this exact copy even when the
    // application directory is different.
    const std::wstring feature_path = dir.wstring() + L"\\nvngx_dlss.dll";
    api_->feature_dll =
        ::LoadLibraryExW(feature_path.c_str(), nullptr,
                         LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS |
                             LOAD_LIBRARY_SEARCH_USER_DIRS);
    if (!api_->feature_dll) {
        detail = "cannot load nvngx_dlss.dll (error " + std::to_string(::GetLastError()) + ")";
        status_ = detail;
        return false;
    }

    const std::wstring core_dir = NgxCoreDirectory();
    std::wstring core_path = core_dir + L"\\_nvngx.dll";
    // With the SM86 proxy active, initialize through the game-facing NGX
    // loader. Initializing through _nvngx first freezes the driver-store
    // generation-A feature path before the proxy can redirect it.
    if (DlssgProxyLoaded() && !core_dir.empty()) {
        const std::wstring loader = core_dir + L"\\nvngx.dll";
        if (::GetFileAttributesW(loader.c_str()) != INVALID_FILE_ATTRIBUTES) {
            core_path = loader;
        }
    } else if (core_dir.empty() ||
               ::GetFileAttributesW(core_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        core_path = dir.wstring() + L"\\_nvngx.dll";
    }
    if (::GetFileAttributesW(core_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        core_path = core_dir + L"\\nvngx.dll";
    }
    if (!core_dir.empty()) {
        ::AddDllDirectory(core_dir.c_str());
    }
    api_->core = ::LoadLibraryExW(core_path.c_str(), nullptr, 0);
    if (!api_->core) {
        detail = "cannot load NGX core (error " + std::to_string(::GetLastError()) + ")";
        status_ = detail;
        return false;
    }

    api_->init =
        reinterpret_cast<InitFn>(::GetProcAddress(api_->core, "NVSDK_NGX_D3D12_Init"));
    api_->get_cap = reinterpret_cast<GetCapFn>(
        ::GetProcAddress(api_->core, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
    api_->create = reinterpret_cast<CreateFn>(
        ::GetProcAddress(api_->core, "NVSDK_NGX_D3D12_CreateFeature"));
    api_->evaluate = reinterpret_cast<EvalFn>(
        ::GetProcAddress(api_->core, "NVSDK_NGX_D3D12_EvaluateFeature"));
    api_->release = reinterpret_cast<ReleaseFn>(
        ::GetProcAddress(api_->core, "NVSDK_NGX_D3D12_ReleaseFeature"));
    api_->destroy_params = reinterpret_cast<DestroyParamsFn>(
        ::GetProcAddress(api_->core, "NVSDK_NGX_D3D12_DestroyParameters"));
    if (!api_->init || !api_->get_cap || !api_->create || !api_->evaluate) {
        detail = "NGX core is missing DLSS exports";
        status_ = detail;
        return false;
    }
    runtime_loaded_ = true;
    status_ = "runtime loaded";
    return true;
}

bool NvDlssSr::Matches(int in_width, int in_height, int out_width, int out_height,
                       int preset, int quality) const {
    return feature_ != nullptr && in_width == in_width_ && in_height == in_height_ &&
           out_width == out_width_ && out_height == out_height_ && preset == preset_ &&
           quality == quality_;
}

bool NvDlssSr::EnsureDevice(std::string& detail) {
    if (device_ready_) {
        return true;
    }
    if (!device_ || !context_) {
        detail = "D3D11 device is not set";
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    device_->QueryInterface(IID_PPV_ARGS(&dxgi_device));
    if (dxgi_device) {
        dxgi_device->GetAdapter(&adapter);
    }
    if (!adapter) {
        detail = "cannot resolve the D3D11 adapter";
        return false;
    }
    // Prefer the highest feature level so the same device can also host the
    // native DLSS-G feature.
    HRESULT created = E_FAIL;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_1,
                                        D3D_FEATURE_LEVEL_12_0,
                                        D3D_FEATURE_LEVEL_11_0};
    for (const auto level : levels) {
        created = D3D12CreateDevice(adapter.Get(), level, IID_PPV_ARGS(&device12_));
        if (SUCCEEDED(created)) {
            break;
        }
    }
    if (FAILED(created)) {
        detail = "D3D12CreateDevice failed";
        return false;
    }
    device_.As(&device1_);
    device_.As(&device5_);
    context_.As(&context4_);
    if (!device1_ || !device5_ || !context4_) {
        detail = "D3D11 device does not expose shared-resource/fence interfaces";
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device12_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue_))) ||
        FAILED(device12_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(&allocator_))) ||
        FAILED(device12_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            allocator_.Get(), nullptr,
                                            IID_PPV_ARGS(&list_)))) {
        detail = "D3D12 command queue/allocation failed";
        return false;
    }

    HANDLE handle = nullptr;
    if (!device5_ || !context4_ ||
        FAILED(device5_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence11_))) ||
        FAILED(fence11_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle)) ||
        FAILED(device12_->OpenSharedHandle(handle, IID_PPV_ARGS(&fence12_)))) {
        detail = "shared D3D11/D3D12 fence creation failed";
        return false;
    }
    ::CloseHandle(handle);
    device_ready_ = true;
    return true;
}

bool NvDlssSr::EnsureCore(std::string& detail) {
    if (core_ready_) {
        return true;
    }
    if (!device12_ || !api_) {
        detail = "DLSS device is not ready";
        return false;
    }
    const std::wstring app_dir = ExeDirectory();
    const int result = api_->init(kAppId, app_dir.c_str(), device12_.Get(),
                                  NVSDK_NGX_Version_API);
    if (!NVSDK_NGX_SUCCEED(static_cast<NVSDK_NGX_Result>(result))) {
        detail = "NGX D3D12 Init failed " + ErrorText(result);
        return false;
    }
    NVSDK_NGX_Parameter* parameters = nullptr;
    const int cap = api_->get_cap(&parameters);
    if (!NVSDK_NGX_SUCCEED(static_cast<NVSDK_NGX_Result>(cap)) || !parameters) {
        detail = "GetCapabilityParameters failed " + ErrorText(cap);
        return false;
    }
    parameters_ = parameters;
    core_ready_ = true;
    MarkNgxInitialized(device12_.Get());
    return true;
}

bool NvDlssSr::Initialize(ID3D11Device* device, ID3D11DeviceContext* context, int in_width,
                          int in_height, int out_width, int out_height, int preset,
                          int quality, std::string& detail) {
    if (!runtime_loaded_ || !device || !context || in_width <= 0 || in_height <= 0 ||
        out_width <= 0 || out_height <= 0) {
        detail = "DLSS SR is not initialized";
        return false;
    }
    if (feature_ && in_width == in_width_ && in_height == in_height_ &&
        out_width == out_width_ && out_height == out_height_ && preset == preset_ &&
        quality == quality_) {
        return true;
    }
    device_ = device;
    context_ = context;
    Shutdown();
    if (!EnsureDevice(detail) || !EnsureCore(detail)) {
        return false;
    }
    in_width_ = in_width;
    in_height_ = in_height;
    out_width_ = out_width;
    out_height_ = out_height;
    if (!CreateTextures(in_width, in_height, out_width, out_height, detail)) {
        return false;
    }
    if (!ClearGuides(detail)) {
        return false;
    }
    if (!CreateFeature(preset, quality, detail)) {
        return false;
    }
    preset_ = preset;
    quality_ = quality;
    initialized_ = true;
    std::fprintf(stderr, "[dlss] SR initialized %dx%d -> %dx%d, preset %d, quality %d\n",
                 in_width, in_height, out_width, out_height, preset, quality);
    return true;
}

bool NvDlssSr::CreateTextures(int in_width, int in_height, int out_width, int out_height,
                              std::string& detail) {
    auto create_shared = [&](int w, int h, Microsoft::WRL::ComPtr<ID3D11Texture2D>& texture,
                             Microsoft::WRL::ComPtr<ID3D12Resource>& resource) -> bool {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(w);
        desc.Height = static_cast<UINT>(h);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &texture))) {
            return false;
        }
        Microsoft::WRL::ComPtr<IDXGIResource1> dxgi;
        texture.As(&dxgi);
        HANDLE handle = nullptr;
        if (!dxgi || FAILED(dxgi->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle))) {
            return false;
        }
        const HRESULT hr = device12_->OpenSharedHandle(handle, IID_PPV_ARGS(&resource));
        ::CloseHandle(handle);
        return SUCCEEDED(hr);
    };

    if (!create_shared(in_width, in_height, input11_, input12_) ||
        !create_shared(out_width, out_height, output11_[0], output12_[0]) ||
        !create_shared(out_width, out_height, output11_[1], output12_[1])) {
        detail = "shared DLSS textures failed";
        return false;
    }
    for (int i = 0; i < kOutputSlots; ++i) {
        if (FAILED(device_->CreateShaderResourceView(output11_[i].Get(), nullptr,
                                                     &output_srv_[i]))) {
            detail = "DLSS output SRV failed";
            return false;
        }
        Microsoft::WRL::ComPtr<IDXGIResource1> dxgi;
        if (SUCCEEDED(output11_[i].As(&dxgi))) {
            HANDLE handle = nullptr;
            if (SUCCEEDED(dxgi->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                                   &handle))) {
                output_handles_[i] = handle;
            }
        }
    }
    output_slot_ = 0;
    last_output_slot_ = 0;

    auto create_guide = [&](int w, int h, DXGI_FORMAT format,
                            Microsoft::WRL::ComPtr<ID3D12Resource>& resource) -> bool {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = static_cast<UINT64>(w);
        desc.Height = static_cast<UINT>(h);
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return SUCCEEDED(device12_->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            IID_PPV_ARGS(&resource)));
    };
    if (!create_guide(in_width, in_height, DXGI_FORMAT_R16G16_FLOAT, motion12_) ||
        !create_guide(in_width, in_height, DXGI_FORMAT_R32_FLOAT, depth12_)) {
        detail = "DLSS zero-guide resources failed";
        return false;
    }
    return true;
}

bool NvDlssSr::ClearGuides(std::string& detail) {
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 2;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device12_->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&guide_heap_)))) {
        detail = "guide descriptor heap failed";
        return false;
    }
    const UINT increment = device12_->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = guide_heap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE cpu1 = cpu0;
    cpu1.ptr += increment;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu0 = guide_heap_->GetGPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu1 = gpu0;
    gpu1.ptr += increment;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
    uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav_desc.Format = DXGI_FORMAT_R16G16_FLOAT;
    device12_->CreateUnorderedAccessView(motion12_.Get(), nullptr, &uav_desc, cpu0);
    uav_desc.Format = DXGI_FORMAT_R32_FLOAT;
    device12_->CreateUnorderedAccessView(depth12_.Get(), nullptr, &uav_desc, cpu1);
    ID3D12DescriptorHeap* heaps[] = {guide_heap_.Get()};
    list_->SetDescriptorHeaps(1, heaps);
    const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    list_->ClearUnorderedAccessViewFloat(gpu0, cpu0, motion12_.Get(), zero, 0, nullptr);
    list_->ClearUnorderedAccessViewFloat(gpu1, cpu1, depth12_.Get(), zero, 0, nullptr);
    return Submit() && WaitPending(detail);
}

bool NvDlssSr::CreateFeature(int preset, int quality, std::string& detail) {
    auto* params = static_cast<NVSDK_NGX_Parameter*>(parameters_);
    params->Set(NVSDK_NGX_Parameter_Width, static_cast<unsigned>(in_width_));
    params->Set(NVSDK_NGX_Parameter_Height, static_cast<unsigned>(in_height_));
    params->Set(NVSDK_NGX_Parameter_OutWidth, static_cast<unsigned>(out_width_));
    params->Set(NVSDK_NGX_Parameter_OutHeight, static_cast<unsigned>(out_height_));
    params->Set(NVSDK_NGX_Parameter_PerfQualityValue,
                     static_cast<NVSDK_NGX_PerfQuality_Value>(
                         std::clamp(quality, 0,
                                    static_cast<int>(NVSDK_NGX_PerfQuality_Value_DLAA))));
    params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
                     static_cast<int>(NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                                      NVSDK_NGX_DLSS_Feature_Flags_AutoExposure));
    params->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
    const char* hints[] = {
        NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
        NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
        NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
        NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
        NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
        NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality,
    };
    for (const char* hint : hints) {
        params->Set(hint, preset);
    }

    NVSDK_NGX_Handle* feature = nullptr;
    const int result = api_->create(list_.Get(), NVSDK_NGX_Feature_SuperSampling, params,
                                    &feature);
    if (!NVSDK_NGX_SUCCEED(static_cast<NVSDK_NGX_Result>(result)) || !feature) {
        detail = "CreateFeature(SR) failed " + ErrorText(result);
        return false;
    }
    feature_ = feature;
    NgxFeatureCreated("dlss");
    if (!Submit() || !WaitPending(detail)) {
        return false;
    }
    return true;
}

std::uint64_t NvDlssSr::resource_bytes() const {
    const auto texture_bytes = [](int w, int h) -> std::uint64_t {
        if (w <= 0 || h <= 0) {
            return 0;
        }
        return static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h) * 4ull;
    };
    std::uint64_t bytes = 0;
    if (input11_) {
        bytes += texture_bytes(in_width_, in_height_);
    }
    for (int i = 0; i < kOutputSlots; ++i) {
        if (output11_[i]) {
            bytes += texture_bytes(out_width_, out_height_);
        }
    }
    // Zero motion/depth guides are 4 bytes per texel in the selected formats.
    if (motion12_) {
        bytes += texture_bytes(in_width_, in_height_);
    }
    if (depth12_) {
        bytes += texture_bytes(in_width_, in_height_);
    }
    if (output_staging_) {
        bytes += texture_bytes(out_width_, out_height_);
    }
    return bytes;
}

bool NvDlssSr::Submit() {
    if (!list_ || !queue_ || !fence12_ || !allocator_) {
        return false;
    }
    auto abort = [this]() {
        if (allocator_ && list_) {
            allocator_->Reset();
            list_->Reset(allocator_.Get(), nullptr);
        }
        have_pending_ = false;
        status_ = "DLSS command submission failed";
    };
    if (FAILED(list_->Close())) {
        abort();
        return false;
    }
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    const UINT64 value = ++fence_value_;
    if (FAILED(queue_->Signal(fence12_.Get(), value))) {
        abort();
        return false;
    }
    pending_value_ = value;
    have_pending_ = true;
    return true;
}

bool NvDlssSr::WaitPending(std::string& detail) {
    if (!have_pending_) {
        return true;
    }
    if (!wait_event_) {
        wait_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    bool completed = false;
    if (wait_event_) {
        if (SUCCEEDED(fence12_->SetEventOnCompletion(pending_value_, wait_event_))) {
            completed = ::WaitForSingleObject(wait_event_, 5000) == WAIT_OBJECT_0;
        }
    } else {
        for (int spin = 0; spin < 5000 && fence12_->GetCompletedValue() < pending_value_; ++spin) {
            ::Sleep(0);
        }
        completed = fence12_->GetCompletedValue() >= pending_value_;
    }
    if (!completed) {
        detail = "DLSS GPU fence timed out";
        return false;
    }
    if (context4_) {
        context4_->Wait(fence11_.Get(), pending_value_);
    }
    allocator_->Reset();
    list_->Reset(allocator_.Get(), nullptr);
    have_pending_ = false;
    shared_input_keepalive_.Reset();
    shared_fence_keepalive_.Reset();
    return true;
}

bool NvDlssSr::Process(const uint8_t* rgba, int width, int height, Frame& out,
                       std::string& detail, bool synchronous) {
    if (!feature_ || !rgba || width != in_width_ || height != in_height_) {
        detail = "DLSS SR is not initialized for this frame size";
        return false;
    }
    const double started = NowMs();
    // Complete the previous submission first. It was queued one source frame
    // ago, so this normally returns immediately; the GPU work overlapped the
    // display interval instead of blocking the presentation thread.
    if (have_pending_) {
        if (!WaitPending(detail)) {
            return false;
        }
        last_output_slot_ = pending_slot_;
        have_output_ = true;
    }
    const int slot = have_output_ ? (last_output_slot_ ^ 1) : 0;
    output_slot_ = slot;
    context_->UpdateSubresource(input11_.Get(), 0, nullptr, rgba,
                                static_cast<UINT>(width) * 4u, 0);
    const UINT64 input_value = ++fence_value_;
    context4_->Signal(fence11_.Get(), input_value);
    context_->Flush();
    queue_->Wait(fence12_.Get(), input_value);
    if (!EvaluateInput(slot, out, detail, synchronous)) {
        return false;
    }
    last_ms_ = NowMs() - started;
    return true;
}

bool NvDlssSr::ProcessShared(HANDLE texture, HANDLE fence, std::uint64_t fence_value,
                             int width, int height, Frame& out, std::string& detail,
                             bool synchronous) {
    if (!feature_ || !texture || !fence || width != in_width_ || height != in_height_) {
        detail = "DLSS SR is not initialized for this shared frame size";
        return false;
    }
    if (!device1_ || !device5_ || !context4_) {
        detail = "DLSS SR shared-input interfaces are unavailable";
        return false;
    }
    const double started = NowMs();
    if (have_pending_) {
        if (!WaitPending(detail)) {
            return false;
        }
        last_output_slot_ = pending_slot_;
        have_output_ = true;
    }
    const int slot = have_output_ ? (last_output_slot_ ^ 1) : 0;
    output_slot_ = slot;

    const std::uint64_t now_tick = ::GetTickCount64();
    Microsoft::WRL::ComPtr<ID3D11Texture2D> shared;
    bool texture_cached = false;
    for (auto& entry : shared_texture_cache_) {
        if (entry.handle && SameKernelObject(entry.handle, texture)) {
            shared = entry.texture;
            entry.last_used = now_tick;
            texture_cached = true;
            break;
        }
    }
    if (!texture_cached) {
        const HRESULT texture_hr =
            device1_->OpenSharedResource1(texture, IID_PPV_ARGS(&shared));
        if (FAILED(texture_hr) || !shared) {
            char text[224];
            std::snprintf(text, sizeof(text),
                          "DLSS SR cannot open the decoder shared texture "
                          "(hr=0x%08lX handle=%p size=%dx%d cache=%zu)",
                          static_cast<unsigned long>(texture_hr),
                          reinterpret_cast<void*>(texture), width, height,
                          shared_texture_cache_.size());
            detail = text;
            return false;
        }
        D3D11_TEXTURE2D_DESC desc{};
        shared->GetDesc(&desc);
        if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
            desc.Width != static_cast<UINT>(width) ||
            desc.Height != static_cast<UINT>(height)) {
            detail = "decoder shared texture format or size does not match DLSS SR";
            return false;
        }
        HANDLE keep = nullptr;
        if (::DuplicateHandle(::GetCurrentProcess(), texture, ::GetCurrentProcess(),
                              &keep, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            if (shared_texture_cache_.size() >= 4) {
                auto oldest = std::min_element(
                    shared_texture_cache_.begin(), shared_texture_cache_.end(),
                    [](const SharedTextureEntry& a, const SharedTextureEntry& b) {
                        return a.last_used < b.last_used;
                    });
                if (oldest != shared_texture_cache_.end()) {
                    if (oldest->handle) {
                        ::CloseHandle(oldest->handle);
                    }
                    shared_texture_cache_.erase(oldest);
                }
            }
            shared_texture_cache_.push_back(
                SharedTextureEntry{keep, shared, width, height, now_tick});
        }
    }
    Microsoft::WRL::ComPtr<ID3D11Fence> producer;
    bool fence_cached = false;
    for (auto& entry : shared_fence_cache_) {
        if (entry.handle && SameKernelObject(entry.handle, fence)) {
            producer = entry.fence;
            entry.last_used = now_tick;
            fence_cached = true;
            break;
        }
    }
    if (!fence_cached) {
        const HRESULT fence_hr =
            device5_->OpenSharedFence(fence, IID_PPV_ARGS(&producer));
        if (FAILED(fence_hr) || !producer) {
            char text[224];
            std::snprintf(text, sizeof(text),
                          "DLSS SR cannot open the decoder shared fence "
                          "(hr=0x%08lX handle=%p value=%llu cache=%zu)",
                          static_cast<unsigned long>(fence_hr),
                          reinterpret_cast<void*>(fence),
                          static_cast<unsigned long long>(fence_value),
                          shared_fence_cache_.size());
            detail = text;
            return false;
        }
        HANDLE keep = nullptr;
        if (::DuplicateHandle(::GetCurrentProcess(), fence, ::GetCurrentProcess(),
                              &keep, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            if (shared_fence_cache_.size() >= 4) {
                auto oldest = std::min_element(
                    shared_fence_cache_.begin(), shared_fence_cache_.end(),
                    [](const SharedFenceEntry& a, const SharedFenceEntry& b) {
                        return a.last_used < b.last_used;
                    });
                if (oldest != shared_fence_cache_.end()) {
                    if (oldest->handle) {
                        ::CloseHandle(oldest->handle);
                    }
                    shared_fence_cache_.erase(oldest);
                }
            }
            shared_fence_cache_.push_back(
                SharedFenceEntry{keep, producer, now_tick});
        }
    }
    // The decoder fence was signalled after the video-processor blit. Queue the
    // wait on the worker's immediate context, then copy on the GPU. No CPU
    // pixel readback or UpdateSubresource is involved.
    context4_->Wait(producer.Get(), fence_value);
    context_->CopyResource(input11_.Get(), shared.Get());
    const UINT64 input_value = ++fence_value_;
    context4_->Signal(fence11_.Get(), input_value);
    context_->Flush();
    queue_->Wait(fence12_.Get(), input_value);
    // Keep both imported resources alive until the queued copy and NGX
    // evaluation have completed. WaitPending() releases them.
    shared_input_keepalive_ = std::move(shared);
    shared_fence_keepalive_ = std::move(producer);
    if (!EvaluateInput(slot, out, detail, synchronous)) {
        shared_input_keepalive_.Reset();
        shared_fence_keepalive_.Reset();
        return false;
    }
    last_ms_ = NowMs() - started;
    return true;
}

bool NvDlssSr::EvaluateInput(int slot, Frame& out, std::string& detail,
                             bool synchronous) {
    auto* params = static_cast<NVSDK_NGX_Parameter*>(parameters_);
    auto barrier = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                       D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        list_->ResourceBarrier(1, &b);
    };
    barrier(input12_.Get(), D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(motion12_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(depth12_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(output12_[slot].Get(), D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    params->Set(NVSDK_NGX_Parameter_Color, input12_.Get());
    params->Set(NVSDK_NGX_Parameter_Output, output12_[slot].Get());
    params->Set(NVSDK_NGX_Parameter_Depth, depth12_.Get());
    params->Set(NVSDK_NGX_Parameter_MotionVectors, motion12_.Get());
    params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.0f);
    params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.0f);
    params->Set(NVSDK_NGX_Parameter_Sharpness, 0.3f);
    params->Set(NVSDK_NGX_Parameter_Reset, 1);
    params->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
    params->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
    params->Set("DLSS.Input.Color.Subrect.Base.X", 0u);
    params->Set("DLSS.Input.Color.Subrect.Base.Y", 0u);
    params->Set("DLSS.Input.Depth.Subrect.Base.X", 0u);
    params->Set("DLSS.Input.Depth.Subrect.Base.Y", 0u);
    params->Set("DLSS.Input.MV.Subrect.Base.X", 0u);
    params->Set("DLSS.Input.MV.Subrect.Base.Y", 0u);
    params->Set("DLSS.Output.Subrect.Base.X", 0u);
    params->Set("DLSS.Output.Subrect.Base.Y", 0u);
    params->Set("DLSS.Render.Subrect.Dimensions.Width",
                     static_cast<unsigned>(in_width_));
    params->Set("DLSS.Render.Subrect.Dimensions.Height",
                     static_cast<unsigned>(in_height_));

    const int result = api_->evaluate(list_.Get(), static_cast<NVSDK_NGX_Handle*>(feature_),
                                      params, nullptr);
    if (!NVSDK_NGX_SUCCEED(static_cast<NVSDK_NGX_Result>(result))) {
        // The command list now contains the failed evaluation. Reset it so the
        // next Process() starts from a clean allocator instead of appending to
        // a list that Submit() will close a second time.
        if (allocator_ && list_) {
            allocator_->Reset();
            list_->Reset(allocator_.Get(), nullptr);
        }
        detail = "EvaluateFeature(SR) failed " + ErrorText(result);
        return false;
    }
    barrier(input12_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON);
    barrier(motion12_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(depth12_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(output12_[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COMMON);
    if (!Submit()) {
        return false;
    }
    pending_slot_ = slot;
    if (synchronous) {
        if (!WaitPending(detail)) {
            return false;
        }
        last_output_slot_ = slot;
        have_output_ = true;
    }
    if (!have_output_) {
        // First frame after a (re)init: the caller needs something to show.
        if (!WaitPending(detail)) {
            return false;
        }
        last_output_slot_ = slot;
        have_output_ = true;
    }
    out.texture = output11_[last_output_slot_];
    out.srv = output_srv_[last_output_slot_];
    status_ = "upscaling";
    return true;
}

bool NvDlssSr::Readback(std::vector<uint8_t>& out, std::string& detail) {
    if (have_pending_) {
        if (!WaitPending(detail)) {
            return false;
        }
        last_output_slot_ = pending_slot_;
        have_output_ = true;
    }
    return ReadbackSlot(last_output_slot_, out, detail);
}

HANDLE NvDlssSr::SharedHandle() const {
    if (!have_output_ || last_output_slot_ < 0 || last_output_slot_ >= kOutputSlots) {
        return nullptr;
    }
    return output_handles_[last_output_slot_];
}

HANDLE NvDlssSr::output_handle(int slot) const {
    return slot >= 0 && slot < kOutputSlots ? output_handles_[slot] : nullptr;
}

bool NvDlssSr::ReadbackSlot(int slot, std::vector<uint8_t>& out, std::string& detail) {
    if (!initialized_ || slot < 0 || slot >= kOutputSlots || !output11_[slot] || !context_ ||
        !device_) {
        detail = "DLSS SR has no output to read back";
        return false;
    }
    ID3D11Texture2D* source = output11_[slot].Get();
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    if (!output_staging_) {
        D3D11_TEXTURE2D_DESC staging = desc;
        staging.Usage = D3D11_USAGE_STAGING;
        staging.BindFlags = 0;
        staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        staging.MiscFlags = 0;
        if (FAILED(device_->CreateTexture2D(&staging, nullptr, &output_staging_))) {
            detail = "cannot create the DLSS readback texture";
            return false;
        }
    }
    context_->CopyResource(output_staging_.Get(), source);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(output_staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        detail = "cannot map the DLSS readback texture";
        return false;
    }
    const size_t row = static_cast<size_t>(desc.Width) * 4;
    out.resize(row * desc.Height);
    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    for (UINT y = 0; y < desc.Height; ++y) {
        std::memcpy(out.data() + row * y, src + static_cast<size_t>(mapped.RowPitch) * y, row);
    }
    context_->Unmap(output_staging_.Get(), 0);
    return true;
}

void NvDlssSr::ClearSharedCache() {
    for (auto& entry : shared_texture_cache_) {
        if (entry.handle) {
            ::CloseHandle(entry.handle);
        }
    }
    shared_texture_cache_.clear();
    for (auto& entry : shared_fence_cache_) {
        if (entry.handle) {
            ::CloseHandle(entry.handle);
        }
    }
    shared_fence_cache_.clear();
}

void NvDlssSr::Shutdown() {
    ClearSharedCache();
    if (feature_ && api_ && api_->release) {
        if (queue_ && fence12_) {
            // Drain before releasing the feature.
            const UINT64 value = ++fence_value_;
            queue_->Signal(fence12_.Get(), value);
            if (wait_event_) {
                if (SUCCEEDED(fence12_->SetEventOnCompletion(value, wait_event_))) {
                    ::WaitForSingleObject(wait_event_, 5000);
                }
            } else {
                for (int spin = 0; spin < 5000 && fence12_->GetCompletedValue() < value; ++spin) {
                    ::Sleep(1);
                }
            }
        }
        api_->release(static_cast<NVSDK_NGX_Handle*>(feature_));
        NgxFeatureReleased("dlss");
        feature_ = nullptr;
    }
    // Capability parameters belong to the core session and are reused when the
    // feature is re-created live (preset/quality/target changes).
    input11_.Reset();
    input12_.Reset();
    for (int i = 0; i < kOutputSlots; ++i) {
        output11_[i].Reset();
        output12_[i].Reset();
        output_srv_[i].Reset();
        if (output_handles_[i]) {
            ::CloseHandle(output_handles_[i]);
            output_handles_[i] = nullptr;
        }
    }
    output_staging_.Reset();
    output_slot_ = 0;
    last_output_slot_ = 0;
    pending_slot_ = 0;
    pending_value_ = 0;
    have_pending_ = false;
    have_output_ = false;
    shared_input_keepalive_.Reset();
    shared_fence_keepalive_.Reset();
    motion12_.Reset();
    depth12_.Reset();
    guide_heap_.Reset();
    if (wait_event_) {
        ::CloseHandle(wait_event_);
        wait_event_ = nullptr;
    }
    in_width_ = 0;
    in_height_ = 0;
    out_width_ = 0;
    out_height_ = 0;
    preset_ = -1;
    quality_ = -1;
    initialized_ = false;
    // The D3D12 device, queue and NGX core stay alive so a settings change can
    // re-create the feature without restarting the app.
}

}  // namespace brp::media
