#include "media/gpu_frame_sampler.h"

#include "media/frame_content.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <d3d11.h>
#include <d3dcompiler.h>

namespace brp::media {
namespace {

constexpr char kGpuSampleShader[] = R"(
Texture2D<float4> Src : register(t0);
RWTexture2D<float> Dst : register(u0);
cbuffer Params : register(b0)
{
    uint Width;
    uint Height;
    uint MarginX;
    uint MarginY;
    uint SpanX;
    uint SpanY;
    uint Mode;
    uint Pad1;
};
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 64 || id.y >= 64)
        return;
    uint sx = MarginX + id.x * SpanX / 64;
    uint sy = MarginY + id.y * SpanY / 64;
    float4 c = Src.Load(int3(sx, sy, 0));
    uint gray;
    if (Mode != 0) {
        gray = (uint)clamp(c.r * 255.0 + 0.5, 0.0, 255.0);
    } else {
        uint r = (uint)clamp(c.r * 255.0 + 0.5, 0.0, 255.0);
        uint g = (uint)clamp(c.g * 255.0 + 0.5, 0.0, 255.0);
        uint b = (uint)clamp(c.b * 255.0 + 0.5, 0.0, 255.0);
        gray = (77u * r + 150u * g + 29u * b) >> 8;
    }
    Dst[id.xy] = (float)gray / 255.0;
}
)";

struct GpuSampleParams {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t margin_x;
    std::uint32_t margin_y;
    std::uint32_t span_x;
    std::uint32_t span_y;
    std::uint32_t mode;
    std::uint32_t pad1;
};

template <typename T>
void ReleasePtr(T*& ptr) {
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

}  // namespace

GpuFrameSampler::~GpuFrameSampler() { Release(); }

void GpuFrameSampler::DestroyObjects() {
    if (stage_) {
        static_cast<ID3D11Texture2D*>(stage_)->Release();
        stage_ = nullptr;
    }
    if (uav_) {
        static_cast<ID3D11UnorderedAccessView*>(uav_)->Release();
        uav_ = nullptr;
    }
    if (texture_) {
        static_cast<ID3D11Texture2D*>(texture_)->Release();
        texture_ = nullptr;
    }
    if (params_) {
        static_cast<ID3D11Buffer*>(params_)->Release();
        params_ = nullptr;
    }
    if (shader_) {
        static_cast<ID3D11ComputeShader*>(shader_)->Release();
        shader_ = nullptr;
    }
    device_ = nullptr;
}

void GpuFrameSampler::Release() {
    DestroyObjects();
    failed_ = false;
}

bool GpuFrameSampler::EnsurePipeline(void* device_ptr) {
    auto* device = static_cast<ID3D11Device*>(device_ptr);
    if (!device) {
        return false;
    }
    if (device_ != device) {
        DestroyObjects();
        failed_ = false;
        device_ = device;
    }
    if (shader_) {
        return true;
    }
    if (failed_) {
        return false;
    }

    ID3DBlob* bytecode = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = ::D3DCompile(
        kGpuSampleShader, sizeof(kGpuSampleShader) - 1, "gpu_frame_sample",
        nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
        &bytecode, &errors);
    if (FAILED(hr) || !bytecode) {
        std::fprintf(stderr, "[decode] GPU sample shader compile failed: %s\n",
                     errors ? static_cast<const char*>(errors->GetBufferPointer())
                            : "unknown error");
        ReleasePtr(errors);
        ReleasePtr(bytecode);
        DestroyObjects();
        device_ = device;
        failed_ = true;
        return false;
    }
    hr = device->CreateComputeShader(
        bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr,
        reinterpret_cast<ID3D11ComputeShader**>(&shader_));
    ReleasePtr(bytecode);
    ReleasePtr(errors);
    if (FAILED(hr) || !shader_) {
        DestroyObjects();
        device_ = device;
        failed_ = true;
        return false;
    }

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(GpuSampleParams);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device->CreateBuffer(&bd, nullptr,
                              reinterpret_cast<ID3D11Buffer**>(&params_));
    if (FAILED(hr) || !params_) {
        DestroyObjects();
        device_ = device;
        failed_ = true;
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = kSampleSide;
    td.Height = kSampleSide;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    hr = device->CreateTexture2D(
        &td, nullptr, reinterpret_cast<ID3D11Texture2D**>(&texture_));
    if (FAILED(hr) || !texture_) {
        DestroyObjects();
        device_ = device;
        failed_ = true;
        return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R8_UNORM;
    uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    hr = device->CreateUnorderedAccessView(
        static_cast<ID3D11Texture2D*>(texture_), &uav,
        reinterpret_cast<ID3D11UnorderedAccessView**>(&uav_));
    if (FAILED(hr) || !uav_) {
        DestroyObjects();
        device_ = device;
        failed_ = true;
        return false;
    }

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = device->CreateTexture2D(
        &sd, nullptr, reinterpret_cast<ID3D11Texture2D**>(&stage_));
    if (FAILED(hr) || !stage_) {
        DestroyObjects();
        device_ = device;
        failed_ = true;
        return false;
    }
    return true;
}

bool GpuFrameSampler::Sample(void* device_ptr, void* context_ptr, void* srv_ptr,
                             int width, int height,
                             std::vector<std::uint8_t>& out, bool luma) {
    auto* device = static_cast<ID3D11Device*>(device_ptr);
    auto* context = static_cast<ID3D11DeviceContext*>(context_ptr);
    auto* srv = static_cast<ID3D11ShaderResourceView*>(srv_ptr);
    if (!device || !context || !srv || width <= 0 || height <= 0) {
        return false;
    }
    if (!EnsurePipeline(device)) {
        return false;
    }

    GpuSampleParams params{};
    params.width = static_cast<std::uint32_t>(width);
    params.height = static_cast<std::uint32_t>(height);
    params.margin_x = static_cast<std::uint32_t>(width / 10);
    params.margin_y = static_cast<std::uint32_t>(height / 10);
    params.span_x = static_cast<std::uint32_t>(
        (std::max)(1, width - 2 * static_cast<int>(params.margin_x)));
    params.span_y = static_cast<std::uint32_t>(
        (std::max)(1, height - 2 * static_cast<int>(params.margin_y)));
    params.mode = luma ? 1u : 0u;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = context->Map(static_cast<ID3D11Buffer*>(params_), 0,
                              D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr)) {
        return false;
    }
    std::memcpy(mapped.pData, &params, sizeof(params));
    context->Unmap(static_cast<ID3D11Buffer*>(params_), 0);

    // Preserve the caller's compute state. The decoder shares this immediate
    // context with the app's SR path, so leaving our CS bindings behind would
    // be a cross-component side effect.
    ID3D11ComputeShader* old_shader = nullptr;
    ID3D11Buffer* old_cb = nullptr;
    ID3D11ShaderResourceView* old_srv = nullptr;
    ID3D11UnorderedAccessView* old_uav = nullptr;
    context->CSGetShader(&old_shader, nullptr, nullptr);
    context->CSGetConstantBuffers(0, 1, &old_cb);
    context->CSGetShaderResources(0, 1, &old_srv);
    context->CSGetUnorderedAccessViews(0, 1, &old_uav);

    auto* shader = static_cast<ID3D11ComputeShader*>(shader_);
    auto* cb = static_cast<ID3D11Buffer*>(params_);
    auto* uav = static_cast<ID3D11UnorderedAccessView*>(uav_);
    context->CSSetShader(shader, nullptr, 0);
    context->CSSetConstantBuffers(0, 1, &cb);
    context->CSSetShaderResources(0, 1, &srv);
    context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    context->Dispatch(8, 8, 1);
    ID3D11ShaderResourceView* null_srv = nullptr;
    ID3D11UnorderedAccessView* null_uav = nullptr;
    ID3D11Buffer* null_cb = nullptr;
    context->CSSetShaderResources(0, 1, &null_srv);
    context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
    context->CSSetShader(nullptr, nullptr, 0);
    context->CSSetConstantBuffers(0, 1, &null_cb);
    context->CopyResource(static_cast<ID3D11Texture2D*>(stage_),
                          static_cast<ID3D11Texture2D*>(texture_));

    context->CSSetShader(old_shader, nullptr, 0);
    context->CSSetConstantBuffers(0, 1, &old_cb);
    context->CSSetShaderResources(0, 1, &old_srv);
    context->CSSetUnorderedAccessViews(0, 1, &old_uav, nullptr);
    ReleasePtr(old_shader);
    ReleasePtr(old_cb);
    ReleasePtr(old_srv);
    ReleasePtr(old_uav);

    hr = context->Map(static_cast<ID3D11Texture2D*>(stage_), 0, D3D11_MAP_READ,
                      0, &mapped);
    if (FAILED(hr)) {
        return false;
    }
    out.resize(kSampleCount);
    const auto* src = static_cast<const std::uint8_t*>(mapped.pData);
    for (int y = 0; y < kSampleSide; ++y) {
        std::memcpy(out.data() + static_cast<std::size_t>(y) * kSampleSide,
                    src + static_cast<std::size_t>(y) * mapped.RowPitch,
                    kSampleSide);
    }
    context->Unmap(static_cast<ID3D11Texture2D*>(stage_), 0);
    return true;
}

}  // namespace brp::media
