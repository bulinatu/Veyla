#include "media/nv_of.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdio>
#include <string>

using Microsoft::WRL::ComPtr;

namespace {

ComPtr<ID3D12Resource> MakeTexture(ID3D12Device* device, DXGI_FORMAT format,
                                   UINT width, UINT height, bool uav) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                     : D3D12_RESOURCE_FLAG_NONE;
    ComPtr<ID3D12Resource> out;
    if (FAILED(device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&out)))) {
        return {};
    }
    return out;
}

}  // namespace

int main() {
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0,
                                 IID_PPV_ARGS(&device)))) {
        std::printf("D3D12CreateDevice failed\n");
        return 1;
    }
    D3D12_COMMAND_QUEUE_DESC qdesc{};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue)))) {
        std::printf("CreateCommandQueue failed\n");
        return 1;
    }
    constexpr UINT kWidth = 2560;
    constexpr UINT kHeight = 1440;
    // NvOF reported 87 (B8G8R8A8_UNORM) as a supported input format.
    auto current = MakeTexture(device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM,
                               kWidth, kHeight, false);
    auto previous = MakeTexture(device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM,
                                kWidth, kHeight, false);
    auto motion = MakeTexture(device.Get(), DXGI_FORMAT_R16G16_FLOAT,
                              kWidth, kHeight, true);
    if (!current || !previous || !motion) {
        std::printf("texture creation failed\n");
        return 1;
    }
    brp::media::NvOf of;
    std::string detail;
    if (!of.Start(device.Get(), queue.Get(), kWidth, kHeight, detail)) {
        std::printf("NvOf::Start failed: %s\n", detail.c_str());
        return 1;
    }
    const bool ok = of.Execute(current.Get(), previous.Get(), motion.Get(), detail);
    std::printf("NvOf::Execute %s: %s\n", ok ? "PASS" : "FAIL",
                detail.c_str());
    return ok ? 0 : 1;
}
