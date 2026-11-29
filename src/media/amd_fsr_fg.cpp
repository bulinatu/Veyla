#include "media/amd_fsr_fg.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>

#include "ffx_api_loader.h"
#include "dx12/ffx_api_dx12.h"
#include "ffx_framegeneration.h"

namespace brp::media {
namespace {

double NowMs() {
    using clock = std::chrono::steady_clock;
    static const clock::time_point start = clock::now();
    return std::chrono::duration<double, std::milli>(clock::now() - start).count();
}

}  // namespace

struct AmdFsrFg::Api {
    HMODULE module = nullptr;
    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxConfigure configure = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;
};

AmdFsrFg::AmdFsrFg() = default;

AmdFsrFg::~AmdFsrFg() {
    Stop();
}

bool AmdFsrFg::LoadRuntime(std::string& detail) {
    if (runtime_loaded_) {
        return true;
    }
    const std::filesystem::path dir(runtime_dir_);
    const std::filesystem::path loader = dir / L"amd_fidelityfx_loader_dx12.dll";
    const std::filesystem::path fg = dir / L"amd_fidelityfx_framegeneration_dx12.dll";
    std::error_code ec;
    if (!std::filesystem::exists(loader, ec)) {
        detail = "amd_fidelityfx_loader_dx12.dll not found in " + dir.string();
        return false;
    }
    if (!std::filesystem::exists(fg, ec)) {
        detail = "amd_fidelityfx_framegeneration_dx12.dll not found in " + dir.string();
        return false;
    }
    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_USER_DIRS);
    ::AddDllDirectory(dir.c_str());
    api_ = std::make_unique<Api>();
    api_->module = ::LoadLibraryExW(loader.c_str(), nullptr,
                                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                        LOAD_LIBRARY_SEARCH_DEFAULT_DIRS |
                                        LOAD_LIBRARY_SEARCH_USER_DIRS);
    if (!api_->module) {
        detail = "cannot load the FSR loader (error " + std::to_string(::GetLastError()) + ")";
        return false;
    }
    api_->create = reinterpret_cast<PfnFfxCreateContext>(
        ::GetProcAddress(api_->module, "ffxCreateContext"));
    api_->destroy = reinterpret_cast<PfnFfxDestroyContext>(
        ::GetProcAddress(api_->module, "ffxDestroyContext"));
    api_->configure = reinterpret_cast<PfnFfxConfigure>(
        ::GetProcAddress(api_->module, "ffxConfigure"));
    api_->query = reinterpret_cast<PfnFfxQuery>(
        ::GetProcAddress(api_->module, "ffxQuery"));
    api_->dispatch = reinterpret_cast<PfnFfxDispatch>(
        ::GetProcAddress(api_->module, "ffxDispatch"));
    if (!api_->create || !api_->destroy || !api_->configure || !api_->dispatch) {
        detail = "FSR frame generation loader is missing exports";
        return false;
    }
    runtime_loaded_ = true;
    return true;
}

bool AmdFsrFg::EnsureDevice(std::string& detail) {
    if (device12_) {
        return true;
    }
    if (!device_) {
        detail = "FSR-G needs a D3D11 device for the adapter";
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (FAILED(device_.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) || !adapter) {
        detail = "cannot resolve the FSR-G adapter";
        return false;
    }
    if (FAILED(::D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                                   IID_PPV_ARGS(&device12_)))) {
        detail = "D3D12CreateDevice failed for FSR-G";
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
        detail = "FSR-G command objects failed";
        return false;
    }
    list_->Close();
    fence_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fence_event_) {
        detail = "FSR-G fence event failed";
        return false;
    }
    return true;
}

bool AmdFsrFg::CreateContext(std::string& detail) {
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = device12_.Get();

    ffxCreateContextDescFrameGenerationVersion version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    version.version = FFX_FRAMEGENERATION_VERSION;
    version.header.pNext = &backend.header;

    ffxCreateContextDescFrameGeneration desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    desc.header.pNext = &version.header;
    desc.flags = 0;
    desc.displaySize = {static_cast<std::uint32_t>(width_),
                        static_cast<std::uint32_t>(height_)};
    desc.maxRenderSize = desc.displaySize;
    desc.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;

    const ffxReturnCode_t result = api_->create(&context_, &desc.header, nullptr);
    if (result != FFX_API_RETURN_OK || !context_) {
        detail = "ffxCreateContext(FrameGeneration) failed (" +
                 std::to_string(result) + ")";
        return false;
    }
    return true;
}

bool AmdFsrFg::CreateResources(std::string& detail) {
    auto texture = [&](DXGI_FORMAT format, int width, int height,
                       D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags,
                       D3D12_HEAP_FLAGS heap_flags,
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
        return SUCCEEDED(device12_->CreateCommittedResource(
            &heap, heap_flags, &desc, state, nullptr, IID_PPV_ARGS(&out)));
    };
    auto output = [&](Microsoft::WRL::ComPtr<ID3D12Resource>& tex,
                      HANDLE& handle) -> bool {
        if (!texture(DXGI_FORMAT_R8G8B8A8_UNORM, width_, height_,
                     D3D12_RESOURCE_STATE_COMMON,
                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_HEAP_FLAG_SHARED, tex)) {
            return false;
        }
        return SUCCEEDED(device12_->CreateSharedHandle(
            tex.Get(), nullptr, GENERIC_ALL, nullptr, &handle));
    };
    for (int set = 0; set < kSets; ++set) {
        if (!output(real_[set], real_handle_[set]) ||
            !output(generated_tex_[set], generated_handle_[set])) {
            detail = "FSR-G output textures failed";
            return false;
        }
    }

    if (!texture(DXGI_FORMAT_R32_FLOAT, width_, height_,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_HEAP_FLAG_NONE,
                 depth_) ||
        !texture(DXGI_FORMAT_R16G16_FLOAT, width_, height_,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_HEAP_FLAG_NONE,
                 motion_)) {
        detail = "FSR-G guide textures failed";
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = 2;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device12_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&guide_heap_)))) {
        detail = "FSR-G guide heap failed";
        return false;
    }
    return ClearGuides(detail);
}

bool AmdFsrFg::ClearGuides(std::string& detail) {
    if (FAILED(allocator_->Reset()) || FAILED(list_->Reset(allocator_.Get(), nullptr))) {
        detail = "FSR-G guide reset failed";
        return false;
    }
    const UINT stride = device12_->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = guide_heap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = guide_heap_->GetGPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_motion = cpu;
    cpu_motion.ptr += stride;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_motion = gpu;
    gpu_motion.ptr += stride;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    device12_->CreateUnorderedAccessView(depth_.Get(), nullptr, &uav, cpu);
    uav.Format = DXGI_FORMAT_R16G16_FLOAT;
    device12_->CreateUnorderedAccessView(motion_.Get(), nullptr, &uav, cpu_motion);
    ID3D12DescriptorHeap* heaps[] = {guide_heap_.Get()};
    list_->SetDescriptorHeaps(1, heaps);
    const float zero[4] = {0, 0, 0, 0};
    const float far_depth[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    list_->ClearUnorderedAccessViewFloat(gpu, cpu, depth_.Get(), far_depth, 0, nullptr);
    list_->ClearUnorderedAccessViewFloat(gpu_motion, cpu_motion, motion_.Get(), zero, 0,
                                         nullptr);
    motion_cpu_ = cpu_motion;
    motion_gpu_ = gpu_motion;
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

bool AmdFsrFg::Start(ID3D11Device* device, const std::wstring& directory, int width,
                     int height, std::string& detail) {
    Stop();
    if (!device || width <= 0 || height <= 0) {
        detail = "FSR-G needs a device and a frame size";
        return false;
    }
    device_ = device;
    runtime_dir_ = directory;
    width_ = width;
    height_ = height;
    if (!LoadRuntime(detail) || !EnsureDevice(detail) || !CreateContext(detail) ||
        !CreateResources(detail)) {
        Stop();
        return false;
    }
    ready_ = true;
    status_ = "FSR-G ready";
    std::fprintf(stderr, "[fsrfg] %dx%d 2x\n", width_, height_);
    return true;
}

ID3D12Resource* AmdFsrFg::OpenInput(HANDLE handle, std::string& detail) {
    for (auto& entry : inputs_) {
        if (entry.handle == handle) {
            return entry.resource.Get();
        }
    }
    if (inputs_.size() >= 4) {
        inputs_.erase(inputs_.begin());
    }
    SharedInput entry;
    entry.handle = handle;
    if (FAILED(device12_->OpenSharedHandle(handle, IID_PPV_ARGS(&entry.resource)))) {
        detail = "FSR-G cannot open the FSR SR output";
        return nullptr;
    }
    ID3D12Resource* resource = entry.resource.Get();
    inputs_.push_back(std::move(entry));
    return resource;
}

bool AmdFsrFg::ProcessShared(HANDLE sr_handle, int width, int height, bool reset,
                             std::string& detail) {
    if (!ready_ || !sr_handle || width != width_ || height != height_) {
        detail = "FSR-G is not initialized for this frame size";
        return false;
    }
    if (!Wait(detail)) {
        return false;
    }
    ID3D12Resource* source = OpenInput(sr_handle, detail);
    if (!source) {
        return false;
    }
    // A failed dispatch can leave the previous list open; close it before the
    // allocator reset so the next frame does not fail forever.
    list_->Close();
    if (FAILED(allocator_->Reset()) || FAILED(list_->Reset(allocator_.Get(), nullptr))) {
        detail = "FSR-G command reset failed";
        return false;
    }
    const double started = NowMs();
    const int set = output_set_;
    auto& real = real_[set];
    auto& generated = generated_tex_[set];

    D3D12_RESOURCE_BARRIER barriers[4]{};
    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Transition.pResource = real.Get();
    barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[1].Transition.pResource = source;
    barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list_->ResourceBarrier(2, barriers);
    list_->CopyResource(real.Get(), source);
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[2].Transition.pResource = generated.Get();
    barriers[2].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[2].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barriers[2].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    list_->ResourceBarrier(3, barriers);

    // A zero-filled motion field means "everything is static" and makes FSR
    // copy the current frame. When the global estimator has no reliable
    // vector, pass an empty resource instead: that enables FSR's internal
    // optical flow, which handles slow pans and moving objects.
    const bool have_motion =
        std::abs(motion_x_) > 0.01f || std::abs(motion_y_) > 0.01f;
    if (have_motion) {
        D3D12_RESOURCE_BARRIER motion_barrier{};
        motion_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        motion_barrier.Transition.pResource = motion_.Get();
        motion_barrier.Transition.Subresource =
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        motion_barrier.Transition.StateBefore =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        motion_barrier.Transition.StateAfter =
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        list_->ResourceBarrier(1, &motion_barrier);
        const float shift[4] = {motion_x_, motion_y_, 0.0f, 0.0f};
        list_->ClearUnorderedAccessViewFloat(motion_gpu_, motion_cpu_,
                                             motion_.Get(), shift, 0, nullptr);
        std::swap(motion_barrier.Transition.StateBefore,
                  motion_barrier.Transition.StateAfter);
        list_->ResourceBarrier(1, &motion_barrier);
    }

    ffxConfigureDescFrameGeneration config{};
    config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    config.swapChain = nullptr;
    config.presentCallback = nullptr;
    config.presentCallbackUserContext = nullptr;
    config.frameGenerationCallback = nullptr;
    config.frameGenerationCallbackUserContext = nullptr;
    config.frameGenerationEnabled = true;
    config.allowAsyncWorkloads = false;
    // The app owns presentation and the pacer. Without this flag the FSR
    // runtime expects the AMD proxy swapchain and rejects a null swapChain.
    config.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    config.onlyPresentGenerated = false;
    config.generationRect = {0, 0, static_cast<std::int32_t>(width_),
                             static_cast<std::int32_t>(height_)};
    config.frameID = frame_id_;
    ffxReturnCode_t result = api_->configure(&context_, &config.header);
    if (result != FFX_API_RETURN_OK) {
        detail = "ffxConfigure(FrameGeneration) failed (" + std::to_string(result) + ")";
        return false;
    }

    ffxDispatchDescFrameGenerationPrepareV2 prep{};
    prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prep.frameID = frame_id_;
    prep.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    prep.commandList = list_.Get();
    prep.renderSize = {static_cast<std::uint32_t>(width_),
                       static_cast<std::uint32_t>(height_)};
    prep.jitterOffset = {0.0f, 0.0f};
    prep.motionVectorScale = {1.0f, 1.0f};
    prep.frameTimeDelta = frame_time_ms_;
    prep.reset = reset;
    prep.cameraNear = 0.1f;
    prep.cameraFar = 1000.0f;
    prep.cameraFovAngleVertical = 1.0f;
    prep.viewSpaceToMetersFactor = 1.0f;
    prep.depth = ffxApiGetResourceDX12(depth_.Get(),
                                       FFX_API_RESOURCE_STATE_COMPUTE_READ);
    prep.motionVectors =
        have_motion
            ? ffxApiGetResourceDX12(motion_.Get(),
                                    FFX_API_RESOURCE_STATE_COMPUTE_READ)
            : FfxApiResource{};
    prep.cameraPosition[0] = 0.0f;
    prep.cameraPosition[1] = 0.0f;
    prep.cameraPosition[2] = 0.0f;
    prep.cameraUp[0] = 0.0f;
    prep.cameraUp[1] = 1.0f;
    prep.cameraUp[2] = 0.0f;
    prep.cameraRight[0] = 1.0f;
    prep.cameraRight[1] = 0.0f;
    prep.cameraRight[2] = 0.0f;
    prep.cameraForward[0] = 0.0f;
    prep.cameraForward[1] = 0.0f;
    prep.cameraForward[2] = 1.0f;
    result = api_->dispatch(&context_, &prep.header);
    if (result != FFX_API_RETURN_OK) {
        detail = "ffxDispatch(FrameGenerationPrepare) failed (" +
                 std::to_string(result) + ")";
        return false;
    }

    ffxDispatchDescFrameGeneration frame{};
    frame.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
    frame.commandList = list_.Get();
    frame.presentColor = ffxApiGetResourceDX12(
        real.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    frame.outputs[0] = ffxApiGetResourceDX12(
        generated.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    frame.numGeneratedFrames = 1;
    frame.reset = reset;
    frame.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    frame.generationRect = {0, 0, static_cast<std::int32_t>(width_),
                            static_cast<std::int32_t>(height_)};
    frame.frameID = frame_id_;
    result = api_->dispatch(&context_, &frame.header);
    if (result != FFX_API_RETURN_OK) {
        detail = "ffxDispatch(FrameGeneration) failed (" + std::to_string(result) + ")";
        return false;
    }

    D3D12_RESOURCE_BARRIER finish[2]{};
    finish[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    finish[0].Transition.pResource = real.Get();
    finish[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    finish[0].Transition.StateBefore =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    finish[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    finish[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    finish[1].Transition.pResource = generated.Get();
    finish[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    finish[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    finish[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    list_->ResourceBarrier(2, finish);
    if (!Submit(detail) || !Wait(detail)) {
        return false;
    }
    frames_.clear();
    frames_.push_back({real_handle_[set], false, set});
    if (!reset) {
        frames_.push_back({generated_handle_[set], true, set});
    }
    generated_ = reset ? 0 : 1;
    interpolation_ok_ = true;
    output_set_ = (set + 1) % kSets;
    ++frame_id_;
    last_ms_ = NowMs() - started;
    status_ = "generating";
    return true;
}

bool AmdFsrFg::Submit(std::string& detail) {
    if (FAILED(list_->Close())) {
        detail = "FSR-G command list close failed";
        return false;
    }
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    submitted_ = ++fence_value_;
    if (FAILED(queue_->Signal(fence_.Get(), submitted_))) {
        detail = "FSR-G queue signal failed";
        return false;
    }
    return true;
}

bool AmdFsrFg::Wait(std::string& detail) {
    if (!submitted_ || !fence_event_) {
        return true;
    }
    if (fence_->GetCompletedValue() < submitted_) {
        if (FAILED(fence_->SetEventOnCompletion(submitted_, fence_event_)) ||
            ::WaitForSingleObject(fence_event_, 5000) != WAIT_OBJECT_0) {
            detail = "FSR-G fence timed out";
            return false;
        }
    }
    return true;
}

void AmdFsrFg::Stop() {
    ready_ = false;
    {
        std::string ignored;
        Wait(ignored);
    }
    if (context_ && api_ && api_->configure) {
        ffxConfigureDescFrameGeneration disable{};
        disable.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        disable.swapChain = nullptr;
        disable.frameGenerationEnabled = false;
        disable.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
        api_->configure(&context_, &disable.header);
    }
    if (context_ && api_ && api_->destroy) {
        api_->destroy(&context_, nullptr);
        context_ = nullptr;
    }
    if (fence_event_) {
        ::CloseHandle(fence_event_);
        fence_event_ = nullptr;
    }
    for (int set = 0; set < kSets; ++set) {
        if (real_handle_[set]) {
            ::CloseHandle(real_handle_[set]);
            real_handle_[set] = nullptr;
        }
        if (generated_handle_[set]) {
            ::CloseHandle(generated_handle_[set]);
            generated_handle_[set] = nullptr;
        }
        real_[set].Reset();
        generated_tex_[set].Reset();
    }
    inputs_.clear();
    depth_.Reset();
    motion_.Reset();
    guide_heap_.Reset();
    frames_.clear();
    output_set_ = 0;
    frame_id_ = 0;
    generated_ = 0;
    submitted_ = 0;
    fence_value_ = 0;
    status_.clear();
}

}  // namespace brp::media
