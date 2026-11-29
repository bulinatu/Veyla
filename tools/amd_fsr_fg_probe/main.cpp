// Empirical probe: can AMD FidelityFX Frame Generation (FSR 3 frame
// interpolation) be driven manually on D3D12 without the AMD swapchain proxy?
//
// Offscreen only. Creates a D3D12 device/queue/list/fence, loads the signed
// amd_fidelityfx_loader_dx12.dll, creates an FG context, configures it with
// swapChain = nullptr, dispatches PrepareV2 + FrameGeneration for two ordinary
// RGBA8 color frames, reads the output back and compares it with A, B and a
// 50/50 blend.
//
// This file is a standalone probe. It does not touch the product code.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#ifndef _WINDOWS
#define _WINDOWS 1
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "ffx_api.h"
#include "ffx_api_loader.h"
#include "dx12/ffx_api_dx12.h"
#include "ffx_framegeneration.h"
#include "dx12/ffx_api_framegeneration_dx12.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kWidth = 1280;
constexpr UINT kHeight = 720;
constexpr UINT kBytesPerPixel = 4;

// ---------------------------------------------------------------------------
// logging
// ---------------------------------------------------------------------------

void Log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stdout, fmt, ap);
    va_end(ap);
    std::fflush(stdout);
}

std::string Narrow(const wchar_t* text) {
    if (!text) return "(null)";
    const int length = ::WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1) return std::string();
    std::string out(static_cast<size_t>(length - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), length, nullptr, nullptr);
    return out;
}

const char* RcName(uint32_t rc) {
    switch (rc) {
        case FFX_API_RETURN_OK: return "OK";
        case FFX_API_RETURN_ERROR: return "ERROR";
        case FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE: return "ERROR_UNKNOWN_DESCTYPE";
        case FFX_API_RETURN_ERROR_RUNTIME_ERROR: return "ERROR_RUNTIME_ERROR";
        case FFX_API_RETURN_NO_PROVIDER: return "NO_PROVIDER";
        case FFX_API_RETURN_ERROR_MEMORY: return "ERROR_MEMORY";
        case FFX_API_RETURN_ERROR_PARAMETER: return "ERROR_PARAMETER";
        case FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE: return "PROVIDER_NO_SUPPORT_NEW_DESCTYPE";
        case 0xFFFFFFFEu: return "PROBE_SEH_EXCEPTION";
        default: return "UNKNOWN";
    }
}

void LogRc(const char* step, uint32_t rc) {
    Log("  %-34s -> %u (0x%08x) %s\n", step, rc, rc, RcName(rc));
}

// FFX debug messages (ffxConfigureDescGlobalDebug). These carry the exact
// validator text from the signed DLL and are the most useful diagnostic.
void FfxMessage(uint32_t type, const wchar_t* message) {
    Log("[ffx %s] %s\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning",
        Narrow(message).c_str());
}

// ---------------------------------------------------------------------------
// SEH-protected FFX calls. A null swapchain is expected to be rejected, but
// we do not want an access violation in the DLL to kill the probe before the
// return code is printed.
// ---------------------------------------------------------------------------

ffxFunctions g_ffx{};

uint32_t SafeCreateContext(ffxContext* context, ffxCreateContextDescHeader* desc,
                           const ffxAllocationCallbacks* memCb) {
    __try {
        return g_ffx.CreateContext(context, desc, memCb);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("  !! SEH exception 0x%08lX in ffxCreateContext\n", GetExceptionCode());
        return 0xFFFFFFFEu;
    }
}

uint32_t SafeDestroyContext(ffxContext* context, const ffxAllocationCallbacks* memCb) {
    __try {
        return g_ffx.DestroyContext(context, memCb);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("  !! SEH exception 0x%08lX in ffxDestroyContext\n", GetExceptionCode());
        return 0xFFFFFFFEu;
    }
}

uint32_t SafeConfigure(ffxContext* context, const ffxConfigureDescHeader* desc) {
    __try {
        return g_ffx.Configure(context, desc);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("  !! SEH exception 0x%08lX in ffxConfigure\n", GetExceptionCode());
        return 0xFFFFFFFEu;
    }
}

uint32_t SafeQuery(ffxContext* context, ffxQueryDescHeader* desc) {
    __try {
        return g_ffx.Query(context, desc);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("  !! SEH exception 0x%08lX in ffxQuery\n", GetExceptionCode());
        return 0xFFFFFFFEu;
    }
}

uint32_t SafeDispatch(ffxContext* context, const ffxDispatchDescHeader* desc) {
    __try {
        return g_ffx.Dispatch(context, desc);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("  !! SEH exception 0x%08lX in ffxDispatch\n", GetExceptionCode());
        return 0xFFFFFFFEu;
    }
}

// ---------------------------------------------------------------------------
// D3D12 plumbing
// ---------------------------------------------------------------------------

ComPtr<ID3D12Device> g_device;
ComPtr<ID3D12CommandQueue> g_queue;
ComPtr<ID3D12CommandAllocator> g_allocator;
ComPtr<ID3D12GraphicsCommandList> g_cmd;
ComPtr<ID3D12Fence> g_fence;
HANDLE g_fenceEvent = nullptr;
uint64_t g_fenceValue = 0;

UINT Align(UINT value, UINT alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

void CheckDeviceRemoved(const char* where) {
    if (!g_device) return;
    const HRESULT reason = g_device->GetDeviceRemovedReason();
    if (FAILED(reason)) {
        Log("  !! device removed at %s: HRESULT 0x%08lx\n", where,
            static_cast<unsigned long>(reason));
    }
}

bool GpuWait() {
    if (!g_queue || !g_fence || !g_fenceEvent) return false;
    const uint64_t value = ++g_fenceValue;
    HRESULT hr = g_queue->Signal(g_fence.Get(), value);
    if (FAILED(hr)) {
        Log("  !! queue Signal failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    hr = g_fence->SetEventOnCompletion(value, g_fenceEvent);
    if (FAILED(hr)) {
        Log("  !! SetEventOnCompletion failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    const DWORD result = ::WaitForSingleObject(g_fenceEvent, 60000);
    if (result != WAIT_OBJECT_0) {
        Log("  !! fence wait returned %lu (timeout/abandoned)\n", result);
        CheckDeviceRemoved("fence wait");
        return false;
    }
    CheckDeviceRemoved("fence wait");
    return true;
}

bool GpuBegin() {
    if (!g_allocator || !g_cmd) return false;
    if (!GpuWait()) return false;
    HRESULT hr = g_allocator->Reset();
    if (FAILED(hr)) {
        Log("  !! allocator Reset failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    hr = g_cmd->Reset(g_allocator.Get(), nullptr);
    if (FAILED(hr)) {
        Log("  !! command list Reset failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    return true;
}

bool GpuExecute() {
    if (!g_cmd || !g_queue) return false;
    HRESULT hr = g_cmd->Close();
    if (FAILED(hr)) {
        Log("  !! command list Close failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    ID3D12CommandList* lists[] = {g_cmd.Get()};
    g_queue->ExecuteCommandLists(1, lists);
    return GpuWait();
}

void Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                D3D12_RESOURCE_STATES after) {
    if (!resource || before == after) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    g_cmd->ResourceBarrier(1, &barrier);
}

ComPtr<ID3D12Resource> CreateTexture(UINT width, UINT height, DXGI_FORMAT format,
                                     D3D12_RESOURCE_STATES initial,
                                     D3D12_RESOURCE_FLAGS flags,
                                     const wchar_t* name) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Alignment = 0;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = flags;

    ComPtr<ID3D12Resource> resource;
    const HRESULT hr = g_device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, initial, nullptr, IID_PPV_ARGS(&resource));
    if (FAILED(hr)) {
        Log("  !! CreateCommittedResource(%ux%u fmt=%d) failed: 0x%08lx\n", width, height,
            static_cast<int>(format), static_cast<unsigned long>(hr));
        return nullptr;
    }
    if (name) resource->SetName(name);
    return resource;
}

ComPtr<ID3D12Resource> CreateBuffer(UINT64 size, D3D12_HEAP_TYPE heapType,
                                    D3D12_RESOURCE_STATES initial, const wchar_t* name) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = heapType;
    heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = 0;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> resource;
    const HRESULT hr = g_device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, initial, nullptr, IID_PPV_ARGS(&resource));
    if (FAILED(hr)) {
        Log("  !! CreateBuffer(%llu) failed: 0x%08lx\n", static_cast<unsigned long long>(size),
            static_cast<unsigned long>(hr));
        return nullptr;
    }
    if (name) resource->SetName(name);
    return resource;
}

// Uploads tightly packed rows into a COPY_DEST texture and leaves it in
// finalState. Source row pitch is in bytes.
void UploadTexture(const ComPtr<ID3D12Resource>& texture, const void* data,
                   UINT sourceRowPitch, D3D12_RESOURCE_STATES finalState) {
    if (!texture || !data) return;
    const D3D12_RESOURCE_DESC desc = texture->GetDesc();

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rowCount = 0;
    UINT64 rowSize = 0;
    UINT64 totalSize = 0;
    g_device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rowCount, &rowSize, &totalSize);
    if (rowCount == 0 || totalSize == 0) {
        Log("  !! GetCopyableFootprints returned empty footprint\n");
        return;
    }

    ComPtr<ID3D12Resource> upload =
        CreateBuffer(totalSize, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
                     L"probe_upload");
    if (!upload) return;

    void* mapped = nullptr;
    HRESULT hr = upload->Map(0, nullptr, &mapped);
    if (FAILED(hr)) {
        Log("  !! upload Map failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return;
    }
    for (UINT y = 0; y < rowCount; ++y) {
        std::memcpy(static_cast<uint8_t*>(mapped) + static_cast<size_t>(y) * footprint.Footprint.RowPitch,
                    static_cast<const uint8_t*>(data) + static_cast<size_t>(y) * sourceRowPitch,
                    static_cast<size_t>(rowSize));
    }
    upload->Unmap(0, nullptr);

    if (!GpuBegin()) return;

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = texture.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = upload.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = footprint;

    g_cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Transition(texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, finalState);
    GpuExecute();
}

std::vector<uint8_t> ReadbackTexture(const ComPtr<ID3D12Resource>& texture,
                                     D3D12_RESOURCE_STATES& state) {
    std::vector<uint8_t> out(static_cast<size_t>(kWidth) * kHeight * kBytesPerPixel, 0);
    if (!texture) return out;

    const UINT rowPitch = Align(kWidth * kBytesPerPixel, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    const UINT64 totalSize = static_cast<UINT64>(rowPitch) * kHeight;

    ComPtr<ID3D12Resource> readback =
        CreateBuffer(totalSize, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                     L"probe_readback");
    if (!readback) return out;

    if (!GpuBegin()) return out;

    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        Transition(texture.Get(), state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        state = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = kWidth;
    dst.PlacedFootprint.Footprint.Height = kHeight;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = rowPitch;

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = texture.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;

    g_cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Transition(texture.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!GpuExecute()) return out;

    void* mapped = nullptr;
    const HRESULT hr = readback->Map(0, nullptr, &mapped);
    if (FAILED(hr)) {
        Log("  !! readback Map failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return out;
    }
    for (UINT y = 0; y < kHeight; ++y) {
        std::memcpy(out.data() + static_cast<size_t>(y) * kWidth * kBytesPerPixel,
                    static_cast<const uint8_t*>(mapped) + static_cast<size_t>(y) * rowPitch,
                    static_cast<size_t>(kWidth) * kBytesPerPixel);
    }
    readback->Unmap(0, nullptr);
    return out;
}

bool CreateDeviceAndQueue() {
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
        debug->EnableDebugLayer();
        Log("D3D12 debug layer: enabled\n");
    } else {
        Log("D3D12 debug layer: unavailable\n");
    }

    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_device));
    if (FAILED(hr)) {
        Log("D3D12CreateDevice failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }

    {
        ComPtr<IDXGIFactory1> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            ComPtr<IDXGIAdapter1> adapter;
            if (SUCCEEDED(factory->EnumAdapters1(0, &adapter))) {
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                    Log("Adapter: %s (vendor 0x%04x device 0x%04x)\n",
                        Narrow(desc.Description).c_str(), desc.VendorId, desc.DeviceId);
                }
            }
        }
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (SUCCEEDED(g_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options,
                                                sizeof(options)))) {
        Log("D3D12 options: ResourceBindingTier=%u, TiledResourcesTier=%u, "
            "ConservativeRasterTier=%u, MaxGPUVirtualAddressBitsPerResource=%u\n",
            static_cast<unsigned>(options.ResourceBindingTier),
            static_cast<unsigned>(options.TiledResourcesTier),
            static_cast<unsigned>(options.ConservativeRasterizationTier),
            options.MaxGPUVirtualAddressBitsPerResource);
    }

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    queueDesc.NodeMask = 0;
    hr = g_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&g_queue));
    if (FAILED(hr)) {
        Log("CreateCommandQueue failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    hr = g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                          IID_PPV_ARGS(&g_allocator));
    if (FAILED(hr)) {
        Log("CreateCommandAllocator failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    hr = g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_allocator.Get(),
                                     nullptr, IID_PPV_ARGS(&g_cmd));
    if (FAILED(hr)) {
        Log("CreateCommandList failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    g_cmd->Close();
    hr = g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence));
    if (FAILED(hr)) {
        Log("CreateFence failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    g_fenceEvent = ::CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (!g_fenceEvent) {
        Log("CreateEventEx failed: %lu\n", ::GetLastError());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// FSR FG resources
// ---------------------------------------------------------------------------

struct Tex {
    ComPtr<ID3D12Resource> resource;
    FfxApiResource ffx{};
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    std::vector<uint8_t> cpu;  // only for color A/B
};

Tex MakeColorTexture(const std::vector<uint8_t>& rgba, const wchar_t* name) {
    Tex tex;
    tex.resource = CreateTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
                                 D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE, name);
    if (!tex.resource) return tex;
    UploadTexture(tex.resource, rgba.data(), kWidth * kBytesPerPixel,
                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tex.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    tex.ffx = ffxApiGetResourceDX12(tex.resource.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    tex.cpu = rgba;
    return tex;
}

Tex MakeZeroTexture(DXGI_FORMAT format, const wchar_t* name) {
    Tex tex;
    tex.resource = CreateTexture(kWidth, kHeight, format, D3D12_RESOURCE_STATE_COPY_DEST,
                                 D3D12_RESOURCE_FLAG_NONE, name);
    if (!tex.resource) return tex;
    // All supported zero formats here are 4 bytes/pixel.
    const std::vector<uint8_t> zeros(static_cast<size_t>(kWidth) * kHeight * 4, 0);
    UploadTexture(tex.resource, zeros.data(), kWidth * 4,
                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tex.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    tex.ffx = ffxApiGetResourceDX12(tex.resource.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    return tex;
}

Tex MakeMotionTexture(const std::vector<uint8_t>& data, const wchar_t* name) {
    Tex tex;
    tex.resource = CreateTexture(kWidth, kHeight, DXGI_FORMAT_R16G16_FLOAT,
                                 D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE,
                                 name);
    if (!tex.resource) return tex;
    UploadTexture(tex.resource, data.data(), kWidth * 4,
                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tex.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    tex.ffx = ffxApiGetResourceDX12(tex.resource.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    return tex;
}

Tex MakeDepthTexture(float value, const wchar_t* name) {
    std::vector<uint8_t> data(static_cast<size_t>(kWidth) * kHeight * 4, 0);
    float* floats = reinterpret_cast<float*>(data.data());
    for (size_t i = 0; i < data.size() / 4; ++i) floats[i] = value;

    Tex tex;
    tex.resource = CreateTexture(kWidth, kHeight, DXGI_FORMAT_R32_FLOAT,
                                 D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE,
                                 name);
    if (!tex.resource) return tex;
    UploadTexture(tex.resource, data.data(), kWidth * 4,
                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tex.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    tex.ffx = ffxApiGetResourceDX12(tex.resource.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    return tex;
}

Tex MakeBarDepthTexture(float barDepth, int barLeft, int barRight, float backgroundDepth,
                        const wchar_t* name) {
    std::vector<uint8_t> data(static_cast<size_t>(kWidth) * kHeight * 4, 0);
    float* floats = reinterpret_cast<float*>(data.data());
    for (int y = 0; y < static_cast<int>(kHeight); ++y) {
        for (int x = 0; x < static_cast<int>(kWidth); ++x) {
            const size_t i = static_cast<size_t>(y) * kWidth + x;
            floats[i] = (x >= barLeft && x < barRight) ? barDepth : backgroundDepth;
        }
    }

    Tex tex;
    tex.resource = CreateTexture(kWidth, kHeight, DXGI_FORMAT_R32_FLOAT,
                                 D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE,
                                 name);
    if (!tex.resource) return tex;
    UploadTexture(tex.resource, data.data(), kWidth * 4,
                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tex.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    tex.ffx = ffxApiGetResourceDX12(tex.resource.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    return tex;
}

// ---------------------------------------------------------------------------
// FFX FG context
// ---------------------------------------------------------------------------

ffxContext g_ctx = nullptr;

struct FgCallbackCtx {
    ffxContext* context = nullptr;
};
FgCallbackCtx g_fgCallbackCtx{&g_ctx};

ffxReturnCode_t FgDispatchCallback(ffxDispatchDescFrameGeneration* params, void* userCtx) {
    auto* ctx = static_cast<FgCallbackCtx*>(userCtx);
    Log("  [frameGenerationCallback] invoked for frameID=%llu\n",
        static_cast<unsigned long long>(params ? params->frameID : 0));
    if (!ctx || !ctx->context) return FFX_API_RETURN_ERROR_PARAMETER;
    return g_ffx.Dispatch(ctx->context, &params->header);
}

ffxReturnCode_t PresentCallback(ffxCallbackDescFrameGenerationPresent* params, void*) {
    Log("  [presentCallback] invoked, generated=%d frameID=%llu\n",
        params ? static_cast<int>(params->isGeneratedFrame) : 0,
        static_cast<unsigned long long>(params ? params->frameID : 0));
    return FFX_API_RETURN_OK;
}

bool LoadFsrRuntime(const std::wstring& directory, std::string& detail) {
    ::SetDllDirectoryW(directory.c_str());

    const std::wstring loaderPath = directory + L"\\amd_fidelityfx_loader_dx12.dll";
    HMODULE loader = ::LoadLibraryExW(loaderPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!loader) {
        detail = "LoadLibraryExW(loader) failed, GetLastError=" +
                 std::to_string(::GetLastError());
        return false;
    }
    ffxLoadFunctions(&g_ffx, loader);
    if (!g_ffx.CreateContext || !g_ffx.DestroyContext || !g_ffx.Configure || !g_ffx.Query ||
        !g_ffx.Dispatch) {
        detail = "loader exports missing";
        return false;
    }
    Log("Loader loaded: %s\n", Narrow(loaderPath.c_str()).c_str());
    return true;
}

void ConfigureGlobalDebug() {
    ffxConfigureDescGlobalDebug debug{};
    debug.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
    debug.header.pNext = nullptr;
    debug.effectId = FFX_API_EFFECT_ID_FRAMEGENERATION;
    debug.fpMessage = &FfxMessage;
    debug.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE;

    uint32_t rc = SafeConfigure(nullptr, &debug.header);
    LogRc("ffxConfigure(global debug, FG effect)", rc);

    // Also try effectId 0 in case this build treats it as "all effects".
    debug.effectId = 0;
    rc = SafeConfigure(nullptr, &debug.header);
    LogRc("ffxConfigure(global debug, effect 0)", rc);
}

struct VersionInfo {
    uint64_t id = 0;
    std::string name;
};

std::vector<VersionInfo> QueryVersions() {
    std::vector<VersionInfo> versions;

    ffxQueryDescGetVersions query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    query.device = g_device.Get();

    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.header.pNext = nullptr;
    backend.device = g_device.Get();
    query.header.pNext = &backend.header;

    uint64_t count = 0;
    uint32_t rc = SafeQuery(nullptr, &query.header);
    LogRc("ffxQuery(frame gen versions, count)", rc);
    if (rc != FFX_API_RETURN_OK || count == 0) {
        Log("  version count = %llu\n", static_cast<unsigned long long>(count));
        return versions;
    }

    std::vector<uint64_t> ids(static_cast<size_t>(count), 0);
    std::vector<const char*> names(static_cast<size_t>(count), nullptr);
    query.outputCount = &count;
    query.versionIds = ids.data();
    query.versionNames = names.data();
    rc = SafeQuery(nullptr, &query.header);
    LogRc("ffxQuery(frame gen versions, list)", rc);
    if (rc != FFX_API_RETURN_OK) return versions;

    for (uint64_t i = 0; i < count; ++i) {
        VersionInfo info;
        info.id = ids[static_cast<size_t>(i)];
        info.name = names[static_cast<size_t>(i)] ? names[static_cast<size_t>(i)] : "(null)";
        versions.push_back(info);
        Log("  version[%llu]: id=0x%016llx name=%s\n",
            static_cast<unsigned long long>(i),
            static_cast<unsigned long long>(info.id), info.name.c_str());
    }
    return versions;
}

uint32_t CreateFgContext(uint64_t overrideVersionId, ffxContext* outContext) {
    ffxCreateContextDescFrameGeneration create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    create.flags = 0;  // no async, no HDR, no display-res MVs
    create.displaySize = {kWidth, kHeight};
    create.maxRenderSize = {kWidth, kHeight};
    create.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;

    ffxCreateContextDescFrameGenerationVersion version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    version.version = FFX_FRAMEGENERATION_VERSION;

    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = g_device.Get();

    ffxOverrideVersion overrideDesc{};
    overrideDesc.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    overrideDesc.versionId = overrideVersionId;

    create.header.pNext = &version.header;
    version.header.pNext = &backend.header;
    backend.header.pNext = overrideVersionId ? &overrideDesc.header : nullptr;
    overrideDesc.header.pNext = nullptr;

    Log("ffxCreateContext(FG %ux%u, backBufferFormat=R8G8B8A8_UNORM, version=0x%08x%s)\n",
        kWidth, kHeight, FFX_FRAMEGENERATION_VERSION,
        overrideVersionId ? ", with ffxOverrideVersion" : "");
    if (overrideVersionId) {
        Log("  override versionId=0x%016llx\n",
            static_cast<unsigned long long>(overrideVersionId));
    }
    const uint32_t rc = SafeCreateContext(outContext, &create.header, nullptr);
    LogRc("ffxCreateContext", rc);
    return rc;
}

void QueryProviderVersion() {
    if (!g_ctx) return;
    ffxQueryGetProviderVersion query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    const uint32_t rc = SafeQuery(&g_ctx, &query.header);
    LogRc("ffxQuery(provider version)", rc);
    if (rc == FFX_API_RETURN_OK) {
        Log("  provider: id=0x%016llx name=%s\n",
            static_cast<unsigned long long>(query.versionId),
            query.versionName ? query.versionName : "(null)");
    }
}

void QueryGpuMemory() {
    if (!g_ctx) return;
    FfxApiEffectMemoryUsage usage{};
    ffxQueryDescFrameGenerationGetGPUMemoryUsage query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE;
    query.gpuMemoryUsageFrameGeneration = &usage;
    const uint32_t rc = SafeQuery(&g_ctx, &query.header);
    LogRc("ffxQuery(GPU memory usage)", rc);
    if (rc == FFX_API_RETURN_OK) {
        Log("  memory: total=%llu MB aliasable=%llu MB\n",
            static_cast<unsigned long long>(usage.totalUsageInBytes / (1024 * 1024)),
            static_cast<unsigned long long>(usage.aliasableUsageInBytes / (1024 * 1024)));
    }
}

// ---------------------------------------------------------------------------
// Frames and analysis
// ---------------------------------------------------------------------------

std::vector<uint8_t> MakeFrame(int barCenter) {
    std::vector<uint8_t> rgba(static_cast<size_t>(kWidth) * kHeight * 4);
    for (int y = 0; y < static_cast<int>(kHeight); ++y) {
        for (int x = 0; x < static_cast<int>(kWidth); ++x) {
            const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;

            // Static dark checkerboard + gradient background.
            int r = 26 + (x * 44 / static_cast<int>(kWidth)) +
                    (y * 18 / static_cast<int>(kHeight));
            int g = r + 6;
            int b = r + 28;
            if (((x / 32) + (y / 32)) & 1) {
                r += 14;
                g += 14;
                b += 14;
            }
            if ((x % 96) == 0) {
                r += 18;
                g += 18;
                b += 18;
            }

            // A clearly moving bright bar, 160 px wide, hard edges and a
            // brighter core so both optical flow and the eye can track it.
            const int left = barCenter - 80;
            if (x >= left && x < left + 160) {
                const int local = x - left;
                r = 235;
                g = 205;
                b = 160;
                if (local >= 48 && local < 112) {
                    r = 255;
                    g = 246;
                    b = 224;
                }
                // Vertical dark marker inside the bar, useful for flow.
                if (local >= 76 && local < 84) {
                    r = 60;
                    g = 60;
                    b = 90;
                }
            }

            rgba[i + 0] = static_cast<uint8_t>(std::clamp(r, 0, 255));
            rgba[i + 1] = static_cast<uint8_t>(std::clamp(g, 0, 255));
            rgba[i + 2] = static_cast<uint8_t>(std::clamp(b, 0, 255));
            rgba[i + 3] = 255;
        }
    }
    return rgba;
}

double Luma(const uint8_t* p) {
    return 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
}

// Minimal IEEE-754 binary32 -> binary16 conversion. The values used here are
// small integers (-520, -64, +64), so this is exact enough.
uint16_t HalfFromFloat(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exponent = static_cast<int32_t>((bits >> 23) & 0xffu) - 127 + 15;
    uint32_t mantissa = bits & 0x7fffffu;
    if (exponent <= 0) {
        if (exponent < -10) return static_cast<uint16_t>(sign);
        mantissa = (mantissa | 0x800000u) >> (1 - exponent);
        return static_cast<uint16_t>(sign | ((mantissa + 0x1000u) >> 13));
    }
    if (exponent >= 31) return static_cast<uint16_t>(sign | 0x7c00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exponent) << 10) |
                                 ((mantissa + 0x1000u) >> 13));
}

void StoreMotionPixel(uint8_t* pixel, float x, float y) {
    const uint16_t hx = HalfFromFloat(x);
    const uint16_t hy = HalfFromFloat(y);
    std::memcpy(pixel + 0, &hx, sizeof(hx));
    std::memcpy(pixel + 2, &hy, sizeof(hy));
}

// Motion for the frame-B bar: the bar moved right by |dx| pixels, so the
// current-to-previous vector on the bar is -dx. Background is static.
std::vector<uint8_t> MakeBarMotion(int barCenterB, float dx) {
    std::vector<uint8_t> motion(static_cast<size_t>(kWidth) * kHeight * 4, 0);
    const int left = barCenterB - 80;
    for (int y = 0; y < static_cast<int>(kHeight); ++y) {
        for (int x = left; x < left + 160; ++x) {
            if (x < 0 || x >= static_cast<int>(kWidth)) continue;
            const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
            StoreMotionPixel(&motion[i], dx, 0.0f);
        }
    }
    return motion;
}

std::vector<uint8_t> MakeUniformMotion(float dx) {
    std::vector<uint8_t> motion(static_cast<size_t>(kWidth) * kHeight * 4, 0);
    for (size_t i = 0; i < motion.size(); i += 4) {
        StoreMotionPixel(&motion[i], dx, 0.0f);
    }
    return motion;
}

int PanPatternR(int x, int y) {
    const int width = static_cast<int>(kWidth) + 64;
    int r = 26 + (x * 44 / width) + (y * 18 / static_cast<int>(kHeight));
    if (((x / 32) + (y / 32)) & 1) r += 14;
    if ((x % 96) == 0) r += 18;
    if (x >= 900 && x < 1060) {
        r = 235;
        if (x >= 948 && x < 1012) r = 255;
        if (x >= 976 && x < 984) r = 60;
    }
    return std::clamp(r, 0, 255);
}

std::vector<uint8_t> MakePanImage(int offset) {
    std::vector<uint8_t> image(static_cast<size_t>(kWidth) * kHeight * 4);
    for (int y = 0; y < static_cast<int>(kHeight); ++y) {
        for (int x = 0; x < static_cast<int>(kWidth); ++x) {
            const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
            const int r = PanPatternR(x + offset, y);
            image[i + 0] = static_cast<uint8_t>(r);
            image[i + 1] = static_cast<uint8_t>(std::clamp(r + 6, 0, 255));
            image[i + 2] = static_cast<uint8_t>(std::clamp(r + 28, 0, 255));
            image[i + 3] = 255;
        }
    }
    return image;
}

// Global camera pan: A(x)=P(x), B(x)=P(x+64). The scene moves left by 64 px,
// so every current-to-previous motion vector is +64. A true half-way
// interpolated frame is P(x+32).
void MakePanPair(std::vector<uint8_t>& a, std::vector<uint8_t>& b) {
    a = MakePanImage(0);
    b = MakePanImage(64);
}

// Weighted horizontal centroid of bright pixels on one row. Background luma is
// below ~95; bar luma is above ~210.
double BarCentroidRow(const std::vector<uint8_t>& rgba, int y) {
    double weighted = 0.0;
    double sum = 0.0;
    for (int x = 0; x < static_cast<int>(kWidth); ++x) {
        const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
        const double w = Luma(&rgba[i]) - 120.0;
        if (w > 0.0) {
            weighted += w;
            sum += w * x;
        }
    }
    return weighted > 1.0 ? sum / weighted : -1.0;
}

struct Analysis {
    double meanOut[3] = {0, 0, 0};
    double meanAbsA = 0.0;
    double meanAbsB = 0.0;
    double meanAbsMid = 0.0;
    double maxAbsA = 0.0;
    double maxAbsB = 0.0;
    double pctWithin2A = 0.0;
    double pctWithin2B = 0.0;
    double alpha = 0.0;
    double residualAfterAlpha = 0.0;
    double barA = -1.0;
    double barB = -1.0;
    double barOut = -1.0;
};

Analysis Analyze(const std::string& label, const std::vector<uint8_t>& a,
                 const std::vector<uint8_t>& b, const std::vector<uint8_t>& out) {
    Analysis s;
    long long samples = 0;
    long long eqA = 0;
    long long eqB = 0;
    double num = 0.0;
    double den = 0.0;

    for (size_t i = 0; i + 2 < out.size(); i += 4) {
        for (int c = 0; c < 3; ++c) {
            const double o = out[i + c];
            const double av = a[i + c];
            const double bv = b[i + c];
            const double d = bv - av;
            s.meanOut[c] += o;
            s.meanAbsA += std::fabs(o - av);
            s.meanAbsB += std::fabs(o - bv);
            s.meanAbsMid += std::fabs(o - 0.5 * (av + bv));
            s.maxAbsA = std::max(s.maxAbsA, std::fabs(o - av));
            s.maxAbsB = std::max(s.maxAbsB, std::fabs(o - bv));
            if (std::fabs(o - av) <= 2.0) ++eqA;
            if (std::fabs(o - bv) <= 2.0) ++eqB;
            num += (o - av) * d;
            den += d * d;
            ++samples;
        }
    }
    if (samples == 0) return s;

    s.meanOut[0] /= static_cast<double>(samples / 3);
    s.meanOut[1] /= static_cast<double>(samples / 3);
    s.meanOut[2] /= static_cast<double>(samples / 3);
    s.meanAbsA /= static_cast<double>(samples);
    s.meanAbsB /= static_cast<double>(samples);
    s.meanAbsMid /= static_cast<double>(samples);
    s.pctWithin2A = 100.0 * static_cast<double>(eqA) / static_cast<double>(samples);
    s.pctWithin2B = 100.0 * static_cast<double>(eqB) / static_cast<double>(samples);
    s.alpha = den > 1e-9 ? num / den : 0.0;

    double residual = 0.0;
    for (size_t i = 0; i + 2 < out.size(); i += 4) {
        for (int c = 0; c < 3; ++c) {
            const double predicted =
                a[i + c] + s.alpha * (static_cast<double>(b[i + c]) - a[i + c]);
            residual += std::fabs(static_cast<double>(out[i + c]) - predicted);
        }
    }
    s.residualAfterAlpha = residual / static_cast<double>(samples);

    s.barA = BarCentroidRow(a, 360);
    s.barB = BarCentroidRow(b, 360);
    s.barOut = BarCentroidRow(out, 360);

    const double meanOutAll = (s.meanOut[0] + s.meanOut[1] + s.meanOut[2]) / 3.0;
    const double predictedBar = (1.0 - s.alpha) * s.barA + s.alpha * s.barB;
    const bool barMatchesAlpha =
        s.barA >= 0.0 && s.barB >= 0.0 && s.barOut >= 0.0 &&
        std::fabs(s.barOut - predictedBar) < 8.0;
    const char* verdict = "AMBIGUOUS";
    if (meanOutAll < 1.0) {
        verdict = "BLACK/EMPTY";
    } else if (s.meanAbsA < 2.0 && s.meanAbsB > 4.0) {
        verdict = "COPY OF A";
    } else if (s.meanAbsB < 2.0 && s.meanAbsA > 4.0) {
        verdict = "COPY OF B";
    } else if (s.meanAbsA > 1.0 && s.meanAbsB > 1.0) {
        if (s.alpha > 0.15 && s.alpha < 0.85 && barMatchesAlpha) {
            verdict = "INTERMEDIATE (motion-compensated; bar position matches alpha)";
        } else if (s.alpha > 0.15 && s.alpha < 0.85 && s.residualAfterAlpha < 18.0) {
            verdict = "INTERMEDIATE (blend-like)";
        } else {
            verdict = "DIFFERS FROM BOTH - NOT A SIMPLE INTERMEDIATE";
        }
    }

    Log("  -- %s --\n", label.c_str());
    Log("     mean RGB out              = (%.2f, %.2f, %.2f)\n", s.meanOut[0], s.meanOut[1],
        s.meanOut[2]);
    Log("     |out-A| mean/max          = %.3f / %.1f   (within<=2: %.2f%%)\n", s.meanAbsA,
        s.maxAbsA, s.pctWithin2A);
    Log("     |out-B| mean/max          = %.3f / %.1f   (within<=2: %.2f%%)\n", s.meanAbsB,
        s.maxAbsB, s.pctWithin2B);
    Log("     |out-0.5(A+B)| mean       = %.3f\n", s.meanAbsMid);
    Log("     least-squares alpha       = %.4f  (out ~= (1-a)A + aB), residual=%.3f\n",
        s.alpha, s.residualAfterAlpha);
    Log("     bar centroid @y=360       = A %.2f, B %.2f, out %.2f, "
        "predicted at alpha %.2f, match=%s\n",
        s.barA, s.barB, s.barOut, predictedBar, barMatchesAlpha ? "yes" : "no");
    Log("     VERDICT: %s\n", verdict);
    return s;
}

void PrintDiff(const char* label, const std::vector<uint8_t>& expected,
               const std::vector<uint8_t>& actual) {
    if (expected.size() != actual.size() || expected.size() < 4) {
        Log("  %s: size mismatch\n", label);
        return;
    }
    double sum = 0.0;
    double maxDiff = 0.0;
    long long samples = 0;
    long long within2 = 0;
    for (size_t i = 0; i + 2 < expected.size(); i += 4) {
        for (int c = 0; c < 3; ++c) {
            const double d = std::fabs(static_cast<double>(expected[i + c]) -
                                       static_cast<double>(actual[i + c]));
            sum += d;
            maxDiff = std::max(maxDiff, d);
            if (d <= 2.0) ++within2;
            ++samples;
        }
    }
    Log("  %s: mean|diff|=%.3f max=%.1f within<=2=%.2f%%\n", label,
        samples ? sum / static_cast<double>(samples) : 0.0, maxDiff,
        samples ? 100.0 * static_cast<double>(within2) / static_cast<double>(samples) : 0.0);
}

std::wstring TempDirectory() {
    wchar_t buffer[MAX_PATH] = {};
    const DWORD length = ::GetTempPathW(MAX_PATH, buffer);
    std::wstring path = length ? std::wstring(buffer, length) : std::wstring(L".");
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    path += L"\\opencode";
    ::CreateDirectoryW(path.c_str(), nullptr);
    return path;
}

bool SaveBmp(const std::wstring& path, const std::vector<uint8_t>& rgba) {
    if (rgba.size() < static_cast<size_t>(kWidth) * kHeight * 4) return false;

    BITMAPFILEHEADER fileHeader{};
    BITMAPINFOHEADER infoHeader{};
    infoHeader.biSize = sizeof(infoHeader);
    infoHeader.biWidth = static_cast<LONG>(kWidth);
    infoHeader.biHeight = -static_cast<LONG>(kHeight);  // top-down
    infoHeader.biPlanes = 1;
    infoHeader.biBitCount = 32;
    infoHeader.biCompression = BI_RGB;
    infoHeader.biSizeImage = kWidth * kHeight * 4;

    fileHeader.bfType = 0x4D42;
    fileHeader.bfOffBits = sizeof(fileHeader) + sizeof(infoHeader);
    fileHeader.bfSize = fileHeader.bfOffBits + infoHeader.biSizeImage;

    std::ofstream file(path.c_str(), std::ios::binary);
    if (!file) return false;
    file.write(reinterpret_cast<const char*>(&fileHeader), sizeof(fileHeader));
    file.write(reinterpret_cast<const char*>(&infoHeader), sizeof(infoHeader));

    std::vector<uint8_t> bgra(static_cast<size_t>(kWidth) * kHeight * 4);
    for (size_t i = 0; i < bgra.size(); i += 4) {
        bgra[i + 0] = rgba[i + 2];
        bgra[i + 1] = rgba[i + 1];
        bgra[i + 2] = rgba[i + 0];
        bgra[i + 3] = rgba[i + 3];
    }
    file.write(reinterpret_cast<const char*>(bgra.data()),
               static_cast<std::streamsize>(bgra.size()));
    return file.good();
}

// ---------------------------------------------------------------------------
// Sequences / variants
// ---------------------------------------------------------------------------

struct Variant {
    std::string label;
    bool callConfigure = true;
    bool freshContext = false;
    void* swapChain = nullptr;
    uint32_t configureFlags = 0;
    uint32_t prepareFlags = 0;
    bool onlyPresentGenerated = false;
    FfxApiFrameGenerationDispatchFunc frameGenerationCallback = nullptr;
    FfxApiPresentCallbackFunc presentCallback = nullptr;
    uint32_t numGeneratedFrames = 1;
    float motionVectorScaleX = 1.0f;
    float motionVectorScaleY = 1.0f;
    bool saveBmps = false;
};

struct OutputTarget {
    ComPtr<ID3D12Resource> resource;
    FfxApiResource ffx{};
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

struct FrameCodes {
    uint32_t configure = 0xFFFFFFFFu;
    uint32_t prepare = 0xFFFFFFFFu;
    uint32_t frameGeneration = 0xFFFFFFFFu;
};

struct FrameStep {
    const Tex* color = nullptr;
    const Tex* motion = nullptr;
    bool reset = false;
    int barCenter = 0;
};

struct SequenceResult {
    std::string label;
    std::vector<FrameCodes> codes;
    // outputs[step][generatedFrameIndex]
    std::vector<std::vector<std::vector<uint8_t>>> outputs;
};

bool RecreateFgContext() {
    if (g_ctx) {
        Log("  recreating FG context (destroy old)\n");
        LogRc("ffxDestroyContext(old)", SafeDestroyContext(&g_ctx, nullptr));
        g_ctx = nullptr;
    }
    const uint32_t rc = CreateFgContext(0, &g_ctx);
    if (rc != FFX_API_RETURN_OK) {
        Log("  !! context recreation failed: %s\n", RcName(rc));
        return false;
    }
    return true;
}

FrameCodes DispatchFrame(uint64_t frameID, const FfxApiResource& presentColor,
                         const std::vector<OutputTarget*>& outputs, bool reset,
                         const Variant& variant, const FfxApiResource& depth,
                         const FfxApiResource& motionVectors) {
    FrameCodes codes;
    if (outputs.empty() || outputs.size() > 4) {
        Log("  !! invalid output count %zu\n", outputs.size());
        return codes;
    }

    if (variant.callConfigure) {
        ffxConfigureDescFrameGeneration config{};
        config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        config.swapChain = variant.swapChain;
        config.presentCallback = variant.presentCallback;
        config.presentCallbackUserContext = nullptr;
        config.frameGenerationCallback = variant.frameGenerationCallback;
        config.frameGenerationCallbackUserContext =
            variant.frameGenerationCallback ? &g_fgCallbackCtx : nullptr;
        config.frameGenerationEnabled = true;
        config.allowAsyncWorkloads = false;
        config.HUDLessColor = FfxApiResource{};
        config.flags = variant.configureFlags;
        config.onlyPresentGenerated = variant.onlyPresentGenerated;
        config.generationRect = {0, 0, static_cast<int32_t>(kWidth),
                                 static_cast<int32_t>(kHeight)};
        config.frameID = frameID;

        codes.configure = SafeConfigure(&g_ctx, &config.header);
        Log("  frame %llu: ffxConfigure(swapChain=%p, flags=0x%x, onlyPresent=%d, "
            "presentCb=%p, fgCb=%p)\n",
            static_cast<unsigned long long>(frameID), config.swapChain, config.flags,
            static_cast<int>(config.onlyPresentGenerated),
            reinterpret_cast<void*>(config.presentCallback),
            reinterpret_cast<void*>(config.frameGenerationCallback));
        LogRc("ffxConfigure", codes.configure);

        if (codes.configure != FFX_API_RETURN_OK) {
            Log("  frame %llu: PrepareV2/FrameGeneration skipped after failed configure\n",
                static_cast<unsigned long long>(frameID));
            return codes;
        }
    } else {
        Log("  frame %llu: ffxConfigure SKIPPED (no-configure variant)\n",
            static_cast<unsigned long long>(frameID));
    }

    if (!GpuBegin()) return codes;

    for (OutputTarget* output : outputs) {
        if (output->state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            Transition(output->resource.Get(), output->state,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            output->state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
    }

    ffxDispatchDescFrameGenerationPrepareV2 prepare{};
    prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prepare.frameID = frameID;
    prepare.flags = variant.prepareFlags;
    prepare.commandList = g_cmd.Get();
    prepare.renderSize = {kWidth, kHeight};
    prepare.jitterOffset = {0.0f, 0.0f};
    prepare.motionVectorScale = {variant.motionVectorScaleX, variant.motionVectorScaleY};
    prepare.frameTimeDelta = 16.67f;
    prepare.reset = reset;
    prepare.cameraNear = 0.1f;
    prepare.cameraFar = 1000.0f;
    prepare.cameraFovAngleVertical = 1.0f;
    prepare.viewSpaceToMetersFactor = 1.0f;
    prepare.depth = depth;
    prepare.motionVectors = motionVectors;
    prepare.cameraPosition[0] = 0.0f;
    prepare.cameraPosition[1] = 1.6f;
    prepare.cameraPosition[2] = -5.0f;
    prepare.cameraUp[0] = 0.0f;
    prepare.cameraUp[1] = 1.0f;
    prepare.cameraUp[2] = 0.0f;
    prepare.cameraRight[0] = 1.0f;
    prepare.cameraRight[1] = 0.0f;
    prepare.cameraRight[2] = 0.0f;
    prepare.cameraForward[0] = 0.0f;
    prepare.cameraForward[1] = 0.0f;
    prepare.cameraForward[2] = 1.0f;

    Log("  frame %llu: ffxDispatch(PrepareV2 reset=%d, flags=0x%x, mvScale=(%.4f,%.4f), "
        "cmd=%p)\n",
        static_cast<unsigned long long>(frameID), static_cast<int>(reset), variant.prepareFlags,
        prepare.motionVectorScale.x, prepare.motionVectorScale.y, prepare.commandList);
    codes.prepare = SafeDispatch(&g_ctx, &prepare.header);
    LogRc("ffxDispatch(PrepareV2)", codes.prepare);

    ffxDispatchDescFrameGeneration frameGeneration{};
    frameGeneration.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
    frameGeneration.commandList = g_cmd.Get();
    frameGeneration.presentColor = presentColor;
    for (size_t i = 0; i < outputs.size(); ++i) {
        frameGeneration.outputs[i] = outputs[i]->ffx;
    }
    frameGeneration.numGeneratedFrames = variant.numGeneratedFrames;
    frameGeneration.reset = reset;
    frameGeneration.backbufferTransferFunction =
        FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    frameGeneration.minMaxLuminance[0] = 0.0f;
    frameGeneration.minMaxLuminance[1] = 0.0f;
    frameGeneration.generationRect = {0, 0, static_cast<int32_t>(kWidth),
                                      static_cast<int32_t>(kHeight)};
    frameGeneration.frameID = frameID;

    Log("  frame %llu: ffxDispatch(FrameGeneration num=%u, reset=%d, presentColor=%p, "
        "output0=%p, cmd=%p)\n",
        static_cast<unsigned long long>(frameID), frameGeneration.numGeneratedFrames,
        static_cast<int>(reset), presentColor.resource,
        outputs[0]->ffx.resource, frameGeneration.commandList);
    codes.frameGeneration = SafeDispatch(&g_ctx, &frameGeneration.header);
    LogRc("ffxDispatch(FrameGeneration)", codes.frameGeneration);

    GpuExecute();
    return codes;
}

SequenceResult RunSequence(const Variant& variant, const Tex& depth,
                           const std::vector<FrameStep>& frames) {
    Log("\n=== SEQUENCE: %s ===\n", variant.label.c_str());
    SequenceResult result;
    result.label = variant.label;

    if (variant.freshContext) {
        if (!RecreateFgContext()) return result;
    }

    const std::wstring temp = TempDirectory();
    static int sequenceIndex = 0;
    const int thisSequence = sequenceIndex++;

    for (size_t step = 0; step < frames.size(); ++step) {
        const FrameStep& input = frames[step];
        if (!input.color || !input.motion) {
            Log("  !! step %zu has no color/motion input\n", step);
            break;
        }

        std::vector<OutputTarget> targets(static_cast<size_t>(variant.numGeneratedFrames));
        std::vector<OutputTarget*> targetPtrs;
        targetPtrs.reserve(targets.size());
        for (uint32_t k = 0; k < variant.numGeneratedFrames; ++k) {
            targets[k].resource = CreateTexture(
                kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"probe_fg_output");
            if (!targets[k].resource) {
                Log("  !! output texture creation failed at step %zu gen %u\n", step, k);
                return result;
            }
            targets[k].ffx = ffxApiGetResourceDX12(
                targets[k].resource.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
            targetPtrs.push_back(&targets[k]);
        }

        const FrameCodes codes =
            DispatchFrame(step, input.color->ffx, targetPtrs, input.reset, variant,
                          depth.ffx, input.motion->ffx);
        result.codes.push_back(codes);
        Log("  step %zu summary: cfg=%s prep=%s fg=%s (bar %d, reset=%d)\n", step,
            RcName(codes.configure), RcName(codes.prepare),
            RcName(codes.frameGeneration), input.barCenter, static_cast<int>(input.reset));

        const Tex* previous = step > 0 ? frames[step - 1].color : input.color;
        const int previousBar = step > 0 ? frames[step - 1].barCenter : input.barCenter;
        std::vector<std::vector<uint8_t>> stepOutputs;

        for (uint32_t k = 0; k < variant.numGeneratedFrames; ++k) {
            const std::vector<uint8_t> image =
                ReadbackTexture(targets[k].resource, targets[k].state);
            stepOutputs.push_back(image);

            char label[512] = {};
            std::snprintf(label, sizeof(label),
                          "%s / step %zu gen %u (prev bar %d -> cur bar %d)",
                          variant.label.c_str(), step, k, previousBar, input.barCenter);
            Analyze(std::string(label), previous->cpu, input.color->cpu, image);

            if (variant.saveBmps) {
                wchar_t path[512] = {};
                std::swprintf(path, 512,
                              L"%s\\fsr_fg_probe_seq%02d_step%zu_gen%u.bmp",
                              temp.c_str(), thisSequence, step, k);
                SaveBmp(path, image);
            }
        }
        result.outputs.push_back(std::move(stepOutputs));
    }
    return result;
}


}  // namespace

int wmain(int argc, wchar_t** argv) {
    const std::wstring runtimeDirectory =
        argc > 1 ? argv[1]
                 : L"amd-fsr";

    Log("=== AMD FSR FG manual-dispatch probe ===\n");
    Log("runtime: %s\n", Narrow(runtimeDirectory.c_str()).c_str());

    std::string loadDetail;
    if (!LoadFsrRuntime(runtimeDirectory, loadDetail)) {
        Log("FATAL: %s\n", loadDetail.c_str());
        return 1;
    }

    if (!CreateDeviceAndQueue()) {
        Log("FATAL: D3D12 setup failed\n");
        return 2;
    }

    ConfigureGlobalDebug();
    const std::vector<VersionInfo> versions = QueryVersions();

    uint32_t createRc = CreateFgContext(0, &g_ctx);
    if (createRc != FFX_API_RETURN_OK) {
        // On a non-AMD GPU the newest advertised version may be an ML provider
        // that cannot run here. Retry each advertised version explicitly.
        for (const VersionInfo& version : versions) {
            if (version.id == 0) continue;
            Log("\nRetrying context creation with override version %s (0x%016llx)\n",
                version.name.c_str(), static_cast<unsigned long long>(version.id));
            ffxContext retryContext = nullptr;
            const uint32_t retryRc = CreateFgContext(version.id, &retryContext);
            if (retryRc == FFX_API_RETURN_OK) {
                if (g_ctx) SafeDestroyContext(&g_ctx, nullptr);
                g_ctx = retryContext;
                createRc = retryRc;
                break;
            }
            if (retryContext) SafeDestroyContext(&retryContext, nullptr);
        }
    }

    if (createRc != FFX_API_RETURN_OK || !g_ctx) {
        Log("FATAL: no usable FG context (last rc=%u %s)\n", createRc, RcName(createRc));
        return 3;
    }
    QueryProviderVersion();
    QueryGpuMemory();

    Log("\nDLLs loaded: loader=%p framegeneration=%p\n", ::GetModuleHandleW(
        L"amd_fidelityfx_loader_dx12.dll"), ::GetModuleHandleW(
        L"amd_fidelityfx_framegeneration_dx12.dll"));

    // Three color frames; bar positions 380 -> 640 -> 900 (260 px per step).
    const std::vector<uint8_t> frameACpu = MakeFrame(380);
    const std::vector<uint8_t> frameBCpu = MakeFrame(640);
    const std::vector<uint8_t> frameCCpu = MakeFrame(900);

    Tex frameA = MakeColorTexture(frameACpu, L"probe_color_A");
    Tex frameB = MakeColorTexture(frameBCpu, L"probe_color_B");
    Tex frameC = MakeColorTexture(frameCCpu, L"probe_color_C");

    // Deliberately empty FfxApiResource wrappers for the mandatory-input tests.
    Tex emptyDepth;
    Tex emptyMotion;

    Tex depthZero = MakeZeroTexture(DXGI_FORMAT_R32_FLOAT, L"probe_depth_zero_R32F");
    Tex depthHalf = MakeDepthTexture(0.5f, L"probe_depth_half_R32F");
    Tex depthOne = MakeDepthTexture(1.0f, L"probe_depth_one_R32F");
    Tex depthBar =
        MakeBarDepthTexture(0.5f, 280, 1000, 1.0f, L"probe_depth_bar_R32F");

    Tex motionZero = MakeZeroTexture(DXGI_FORMAT_R16G16_FLOAT, L"probe_motion_zero_RG16F");
    Tex motionB260 =
        MakeMotionTexture(MakeBarMotion(640, -260.0f), L"probe_motion_bar_B_260");
    Tex motionC260 =
        MakeMotionTexture(MakeBarMotion(900, -260.0f), L"probe_motion_bar_C_260");
    Tex motionB520 =
        MakeMotionTexture(MakeBarMotion(900, -520.0f), L"probe_motion_bar_B_520");

    Tex motionUniform520 =
        MakeMotionTexture(MakeUniformMotion(-520.0f), L"probe_motion_uniform_520");
    Tex motionUniform520Plus =
        MakeMotionTexture(MakeUniformMotion(520.0f), L"probe_motion_uniform_plus520");
    Tex motionUniform520Uv = MakeMotionTexture(
        MakeUniformMotion(-520.0f / static_cast<float>(kWidth)),
        L"probe_motion_uniform_520_uv");
    Tex motionUniform260 =
        MakeMotionTexture(MakeUniformMotion(-260.0f), L"probe_motion_uniform_260");
    Tex motionUniform260Uv = MakeMotionTexture(
        MakeUniformMotion(-260.0f / static_cast<float>(kWidth)),
        L"probe_motion_uniform_260_uv");

    // Global pan pair: A(x)=P(x), B(x)=P(x+64), so every current->previous
    // motion vector is +64 px.
    std::vector<uint8_t> panACpu;
    std::vector<uint8_t> panBCpu;
    MakePanPair(panACpu, panBCpu);
    const std::vector<uint8_t> panMidCpu = MakePanImage(32);
    Tex panA = MakeColorTexture(panACpu, L"probe_color_pan_A");
    Tex panB = MakeColorTexture(panBCpu, L"probe_color_pan_B");
    Tex panMotion =
        MakeMotionTexture(MakeUniformMotion(64.0f), L"probe_motion_pan");

    // Same pan, but 260 px per frame: tests whether large global motion works.
    const std::vector<uint8_t> pan260ACpu = MakePanImage(0);
    const std::vector<uint8_t> pan260BCpu = MakePanImage(260);
    const std::vector<uint8_t> pan260MidCpu = MakePanImage(130);
    Tex pan260A = MakeColorTexture(pan260ACpu, L"probe_color_pan260_A");
    Tex pan260B = MakeColorTexture(pan260BCpu, L"probe_color_pan260_B");
    Tex pan260Motion =
        MakeMotionTexture(MakeUniformMotion(260.0f), L"probe_motion_pan260");

    // Two-generated-frames reference positions for the 64 px pan.
    const std::vector<uint8_t> panThirdCpu = MakePanImage(21);
    const std::vector<uint8_t> panTwoThirdCpu = MakePanImage(43);

    // Small moving object: bar 600 -> 616 -> 632 (16 px/frame).
    Tex frameA16 = MakeColorTexture(MakeFrame(600), L"probe_color_A16");
    Tex frameB16 = MakeColorTexture(MakeFrame(616), L"probe_color_B16");
    Tex frameC16 = MakeColorTexture(MakeFrame(632), L"probe_color_C16");
    Tex motionB16 =
        MakeMotionTexture(MakeBarMotion(616, -16.0f), L"probe_motion_B16");
    Tex motionC16 =
        MakeMotionTexture(MakeBarMotion(632, -16.0f), L"probe_motion_C16");

    // Medium moving object: bar 600 -> 664 -> 728 (64 px/frame).
    Tex frameB64 = MakeColorTexture(MakeFrame(664), L"probe_color_B64");
    Tex frameC64 = MakeColorTexture(MakeFrame(728), L"probe_color_C64");
    Tex motionB64 =
        MakeMotionTexture(MakeBarMotion(664, -64.0f), L"probe_motion_B64");
    Tex motionC64 =
        MakeMotionTexture(MakeBarMotion(728, -64.0f), L"probe_motion_C64");

    if (!frameA.resource || !frameB.resource || !frameC.resource ||
        !depthZero.resource || !depthHalf.resource || !depthOne.resource ||
        !depthBar.resource ||
        !motionZero.resource || !motionB260.resource || !motionC260.resource ||
        !motionB520.resource || !motionUniform520.resource ||
        !motionUniform520Plus.resource || !motionUniform520Uv.resource ||
        !motionUniform260.resource || !motionUniform260Uv.resource ||
        !panA.resource || !panB.resource || !panMotion.resource ||
        !pan260A.resource || !pan260B.resource || !pan260Motion.resource ||
        !frameA16.resource || !frameB16.resource || !frameC16.resource ||
        !motionB16.resource || !motionC16.resource ||
        !frameB64.resource || !frameC64.resource || !motionB64.resource ||
        !motionC64.resource) {
        Log("FATAL: input texture creation failed\n");
        return 4;
    }

    Log("\nInputs: 3 color frames A/B/C with bars at 380/640/900; "
        "depth=R32_FLOAT variants 0/0.5/1.0; motion=R16G16_FLOAT variants "
        "zero / bar(-260) / bar(-520) / uniform(-520) / uniform(+520) / "
        "uniform(-520/1280, scale=1280) / uniform(-260) / uniform(-260/1280) / pan(+64); "
        "output=R8G8B8A8_UNORM UAV\n");

    struct SeqDef {
        Variant variant;
        const Tex* depth = nullptr;
        std::vector<FrameStep> frames;
    };

    std::vector<SeqDef> sequences;
    auto addSequence = [&](Variant variant, const Tex& depth,
                           std::vector<FrameStep> frames) {
        sequences.push_back({std::move(variant), &depth, std::move(frames)});
    };

    const uint32_t notify = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;

    Variant notifyBoth;
    notifyBoth.configureFlags = notify;
    notifyBoth.prepareFlags = notify;

    {
        Variant v;
        v.label = "01 baseline flags=0 swapChain=null, 3 frames, zero MV, depth 0";
        v.freshContext = true;
        addSequence(v, depthZero,
                    {{&frameA, &motionZero, true, 380},
                     {&frameB, &motionZero, false, 640},
                     {&frameC, &motionZero, false, 900}});
    }
    {
        Variant v;
        v.label = "02 no configure at all (clean context), 3 frames, zero MV, depth 0";
        v.callConfigure = false;
        v.freshContext = true;
        addSequence(v, depthZero,
                    {{&frameA, &motionZero, true, 380},
                     {&frameB, &motionZero, false, 640},
                     {&frameC, &motionZero, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "03 notify, 3 frames, zero MV, depth 0";
        v.freshContext = true;
        addSequence(v, depthZero,
                    {{&frameA, &motionZero, true, 380},
                     {&frameB, &motionZero, false, 640},
                     {&frameC, &motionZero, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "04 notify, 3 frames, bar MV -260, depth 0";
        v.saveBmps = true;
        addSequence(v, depthZero,
                    {{&frameA, &motionZero, true, 380},
                     {&frameB, &motionB260, false, 640},
                     {&frameC, &motionC260, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "05 notify, 3 frames, bar MV -260, depth 0.5";
        v.saveBmps = true;
        addSequence(v, depthHalf,
                    {{&frameA, &motionZero, true, 380},
                     {&frameB, &motionB260, false, 640},
                     {&frameC, &motionC260, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "06 notify, 3 frames, bar MV -260, depth 1.0";
        v.saveBmps = true;
        addSequence(v, depthOne,
                    {{&frameA, &motionZero, true, 380},
                     {&frameB, &motionB260, false, 640},
                     {&frameC, &motionC260, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "07 notify, 2 frames A->B, uniform MV -520 px, depth 1.0";
        addSequence(v, depthOne,
                    {{&frameA, &motionUniform520, true, 380},
                     {&frameB, &motionUniform520, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "08 notify, 2 frames A->B, UV MV -520/1280 scale 1280, depth 1.0";
        v.motionVectorScaleX = static_cast<float>(kWidth);
        v.motionVectorScaleY = static_cast<float>(kHeight);
        addSequence(v, depthOne,
                    {{&frameA, &motionUniform520Uv, true, 380},
                     {&frameB, &motionUniform520Uv, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "09 notify, 2 frames A->B, uniform MV +520 px (opposite sign), depth 1.0";
        addSequence(v, depthOne,
                    {{&frameA, &motionUniform520Plus, true, 380},
                     {&frameB, &motionUniform520Plus, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "10 notify, 3 frames, uniform MV -260 px, depth 1.0";
        addSequence(v, depthOne,
                    {{&frameA, &motionUniform260, true, 380},
                     {&frameB, &motionUniform260, false, 640},
                     {&frameC, &motionUniform260, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "11 notify, 3 frames, UV MV -260/1280 scale 1280, depth 1.0";
        v.motionVectorScaleX = static_cast<float>(kWidth);
        v.motionVectorScaleY = static_cast<float>(kHeight);
        addSequence(v, depthOne,
                    {{&frameA, &motionUniform260Uv, true, 380},
                     {&frameB, &motionUniform260Uv, false, 640},
                     {&frameC, &motionUniform260Uv, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "12 notify, 2 frames A->B, numGeneratedFrames=2, uniform MV -520 px, depth 1.0";
        v.numGeneratedFrames = 2;
        v.saveBmps = true;
        addSequence(v, depthOne,
                    {{&frameA, &motionUniform520, true, 380},
                     {&frameB, &motionUniform520, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "13 notify in configure only (prepare flags=0), 2 frames A->B, bar MV -520, depth 1.0";
        v.prepareFlags = 0;
        v.saveBmps = true;
        addSequence(v, depthOne,
                    {{&frameA, &motionZero, true, 380},
                     {&frameB, &motionB520, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "14 notify both flags (control), 2 frames A->B, bar MV -520, depth 1.0";
        v.saveBmps = true;
        addSequence(v, depthOne,
                    {{&frameA, &motionZero, true, 380},
                     {&frameB, &motionB520, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "15 notify, pan pair, uniform MV +64 px, depth 1.0";
        addSequence(v, depthOne,
                    {{&panA, &panMotion, true, 980},
                     {&panB, &panMotion, false, 916}});
    }
    {
        Variant v = notifyBoth;
        v.label = "16 notify, pan pair, uniform MV +64 px, depth 0.5";
        addSequence(v, depthHalf,
                    {{&panA, &panMotion, true, 980},
                     {&panB, &panMotion, false, 916}});
    }
    {
        Variant v = notifyBoth;
        v.label = "17 notify, pan pair, uniform MV +64 px, depth 0.0";
        addSequence(v, depthZero,
                    {{&panA, &panMotion, true, 980},
                     {&panB, &panMotion, false, 916}});
    }
    {
        Variant v = notifyBoth;
        v.label = "18 notify, 3 frames, bar MV -260, depth bar=0.5 bg=1.0";
        v.saveBmps = true;
        addSequence(v, depthBar,
                    {{&frameA, &motionZero, true, 380},
                     {&frameB, &motionB260, false, 640},
                     {&frameC, &motionC260, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "19 notify, pan 260 px, uniform MV +260, depth 1.0";
        addSequence(v, depthOne,
                    {{&pan260A, &pan260Motion, true, 980},
                     {&pan260B, &pan260Motion, false, 720}});
    }
    {
        Variant v = notifyBoth;
        v.label = "20 notify, bar moves 16 px/frame (600->616->632), bar MV -16, depthBar";
        addSequence(v, depthBar,
                    {{&frameA16, &motionZero, true, 600},
                     {&frameB16, &motionB16, false, 616},
                     {&frameC16, &motionC16, false, 632}});
    }
    {
        Variant v = notifyBoth;
        v.label = "21 notify, bar moves 64 px/frame (600->664->728), bar MV -64, depthBar";
        addSequence(v, depthBar,
                    {{&frameA16, &motionZero, true, 600},
                     {&frameB64, &motionB64, false, 664},
                     {&frameC64, &motionC64, false, 728}});
    }
    {
        Variant v = notifyBoth;
        v.label = "22 notify, pan 64 px, numGeneratedFrames=2, uniform MV +64, depth 1.0";
        v.numGeneratedFrames = 2;
        v.saveBmps = true;
        addSequence(v, depthOne,
                    {{&panA, &panMotion, true, 980},
                     {&panB, &panMotion, false, 916}});
    }
    {
        Variant v = notifyBoth;
        v.label = "23 notify, pan 64 px, EMPTY depth + EMPTY motion";
        addSequence(v, emptyDepth,
                    {{&panA, &emptyMotion, true, 980},
                     {&panB, &emptyMotion, false, 916}});
    }
    {
        Variant v = notifyBoth;
        v.label = "24 notify, pan 64 px, depth 1.0 + EMPTY motion";
        addSequence(v, depthOne,
                    {{&panA, &emptyMotion, true, 980},
                     {&panB, &emptyMotion, false, 916}});
    }
    {
        Variant v = notifyBoth;
        v.label = "25 notify, 3 frames bar 260 px/frame, EMPTY depth + EMPTY motion";
        v.saveBmps = true;
        addSequence(v, emptyDepth,
                    {{&frameA, &emptyMotion, true, 380},
                     {&frameB, &emptyMotion, false, 640},
                     {&frameC, &emptyMotion, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "26 notify, 3 frames bar 260 px/frame, depth 1.0 + EMPTY motion";
        v.saveBmps = true;
        addSequence(v, depthOne,
                    {{&frameA, &emptyMotion, true, 380},
                     {&frameB, &emptyMotion, false, 640},
                     {&frameC, &emptyMotion, false, 900}});
    }
    {
        Variant v = notifyBoth;
        v.label = "27 notify, pan 260 px, EMPTY depth + EMPTY motion";
        addSequence(v, emptyDepth,
                    {{&pan260A, &emptyMotion, true, 980},
                     {&pan260B, &emptyMotion, false, 720}});
    }

    std::vector<SequenceResult> results;
    results.reserve(sequences.size());
    for (const SeqDef& sequence : sequences) {
        results.push_back(RunSequence(sequence.variant, *sequence.depth, sequence.frames));
    }

    Log("\n=== SUMMARY TABLE ===\n");
    for (const SequenceResult& result : results) {
        Log("%s\n", result.label.c_str());
        for (size_t step = 0; step < result.codes.size(); ++step) {
            Log("  step%zu cfg=%s prep=%s fg=%s\n", step,
                RcName(result.codes[step].configure), RcName(result.codes[step].prepare),
                RcName(result.codes[step].frameGeneration));
        }
    }

    // The pan sequences have known exact references. A true half-way frame is
    // P(x+32); with numGeneratedFrames=2 the two outputs should be near
    // P(x+21) and P(x+43).
    for (const SequenceResult& result : results) {
        const bool isPan64 = result.label.rfind("15 ", 0) == 0 ||
                             result.label.rfind("16 ", 0) == 0 ||
                             result.label.rfind("17 ", 0) == 0;
        if (isPan64 && result.outputs.size() >= 2 && !result.outputs[1].empty()) {
            Log("\n=== KNOWN-MIDPOINT CHECK: %s ===\n", result.label.c_str());
            const std::vector<uint8_t>& generated = result.outputs[1][0];
            PrintDiff("generated vs pan A (P(x+0))", panACpu, generated);
            PrintDiff("generated vs pan B (P(x+64))", panBCpu, generated);
            PrintDiff("generated vs pan MID (P(x+32))", panMidCpu, generated);
        }
        if ((result.label.rfind("19 ", 0) == 0 ||
             result.label.rfind("27 ", 0) == 0) &&
            result.outputs.size() >= 2 && !result.outputs[1].empty()) {
            Log("\n=== KNOWN-MIDPOINT CHECK: %s ===\n", result.label.c_str());
            const std::vector<uint8_t>& generated = result.outputs[1][0];
            PrintDiff("generated vs pan260 A (P(x+0))", pan260ACpu, generated);
            PrintDiff("generated vs pan260 B (P(x+260))", pan260BCpu, generated);
            PrintDiff("generated vs pan260 MID (P(x+130))", pan260MidCpu, generated);
        }
        if (result.label.rfind("22 ", 0) == 0 && result.outputs.size() >= 2) {
            Log("\n=== TWO-GENERATED-FRAMES CHECK: %s ===\n", result.label.c_str());
            for (size_t k = 0; k < result.outputs[1].size(); ++k) {
                const std::vector<uint8_t>& generated = result.outputs[1][k];
                Log(" generated[%zu]:\n", k);
                PrintDiff("  vs pan A (P(x+0))", panACpu, generated);
                PrintDiff("  vs pan B (P(x+64))", panBCpu, generated);
                PrintDiff("  vs pan MID (P(x+32))", panMidCpu, generated);
                PrintDiff("  vs pan 1/3 (P(x+21))", panThirdCpu, generated);
                PrintDiff("  vs pan 2/3 (P(x+43))", panTwoThirdCpu, generated);
            }
        }
    }

    if (g_ctx) {
        Log("\nDisabling FG before destroy...\n");
        ffxConfigureDescFrameGeneration disable{};
        disable.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        disable.swapChain = nullptr;
        disable.frameGenerationEnabled = false;
        disable.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
        disable.generationRect = {0, 0, static_cast<int32_t>(kWidth),
                                  static_cast<int32_t>(kHeight)};
        disable.frameID = 2;
        LogRc("ffxConfigure(disable)", SafeConfigure(&g_ctx, &disable.header));
        LogRc("ffxDestroyContext", SafeDestroyContext(&g_ctx, nullptr));
    }

    if (g_cmd) g_cmd.Reset();
    if (g_allocator) g_allocator.Reset();
    if (g_queue) g_queue.Reset();
    if (g_fence) g_fence.Reset();
    if (g_fenceEvent) ::CloseHandle(g_fenceEvent);
    g_device.Reset();

    Log("\nProbe complete.\n");
    return 0;
}
