// Deterministic content-signature tests plus a hardware GPU/CPU consistency
// check. The GPU part is skipped when no D3D11 device can be created; the CPU
// classifier tests always run.
#include "media/frame_content.h"
#include "media/gpu_frame_sampler.h"

#include <d3d11.h>
#include <d3d11_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_gpu_skips = 0;

void Expect(bool condition, const std::string& message) {
    if (condition) {
        std::printf("  ok   %s\n", message.c_str());
    } else {
        std::printf("  FAIL %s\n", message.c_str());
        ++g_failures;
    }
}

struct RgbaFrame {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> pixels;
};

std::uint8_t HashByte(int x, int y, int phase) {
    std::uint32_t v = static_cast<std::uint32_t>(x) * 374761393u +
                      static_cast<std::uint32_t>(y) * 668265263u +
                      static_cast<std::uint32_t>(phase) * 2246822519u;
    v = (v ^ (v >> 13)) * 1274126177u;
    return static_cast<std::uint8_t>((v ^ (v >> 16)) & 0xff);
}

RgbaFrame MakeFrame(int width, int height, int pattern, int phase) {
    RgbaFrame frame;
    frame.width = width;
    frame.height = height;
    frame.pixels.resize(static_cast<std::size_t>(width) * height * 4);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            std::uint8_t r = 0;
            std::uint8_t g = 0;
            std::uint8_t b = 0;
            switch (pattern) {
                case 0:
                    r = 32;
                    g = 64;
                    b = 96;
                    break;
                case 1:
                    r = 224;
                    g = 192;
                    b = 160;
                    break;
                case 2:
                    r = ((x / 16 + y / 16 + phase) & 1) ? 230 : 20;
                    g = r;
                    b = static_cast<std::uint8_t>(255 - r);
                    break;
                case 3:
                    r = static_cast<std::uint8_t>(
                        width > 1 ? (x * 255) / (width - 1) : 0);
                    g = static_cast<std::uint8_t>(
                        height > 1 ? (y * 255) / (height - 1) : 0);
                    b = static_cast<std::uint8_t>((x + y + phase * 37) & 0xff);
                    break;
                case 4: {
                    const bool left = (x < width / 2) ^ ((phase & 1) != 0);
                    r = left ? 240 : 16;
                    g = r;
                    b = r;
                    break;
                }
                case 5: {
                    // Moving world with a distinct phase offset.
                    r = static_cast<std::uint8_t>(
                        width > 1 ? (x * 180) / (width - 1) + 30 + phase * 20
                                  : 30 + phase * 20);
                    g = static_cast<std::uint8_t>(
                        height > 1 ? (y * 160) / (height - 1) + 40 + phase * 15
                                   : 40 + phase * 15);
                    b = static_cast<std::uint8_t>(110 + phase * 10);
                    break;
                }
                case 6: {
                    // Same world as pattern 5 phase 1, with a small animated
                    // HUD in the corner that the 10% sample margin must ignore.
                    r = static_cast<std::uint8_t>(
                        width > 1 ? (x * 180) / (width - 1) + 50 : 50);
                    g = static_cast<std::uint8_t>(
                        height > 1 ? (y * 160) / (height - 1) + 55 : 55);
                    b = 120;
                    if (x < width / 16 && y < height / 16) {
                        const std::uint8_t hud =
                            static_cast<std::uint8_t>((phase & 1) ? 255 : 0);
                        r = hud;
                        g = static_cast<std::uint8_t>(255 - hud);
                        b = hud;
                    }
                    break;
                }
                default:
                    r = HashByte(x, y, phase);
                    g = HashByte(x + 17, y + 31, phase);
                    b = HashByte(x + 53, y + 7, phase);
                    break;
            }
            const std::size_t i =
                (static_cast<std::size_t>(y) * width + x) * 4;
            frame.pixels[i + 0] = r;
            frame.pixels[i + 1] = g;
            frame.pixels[i + 2] = b;
            frame.pixels[i + 3] = 255;
        }
    }
    return frame;
}

std::vector<std::uint8_t> MakeSample(int pattern, int phase) {
    const RgbaFrame frame = MakeFrame(256, 256, pattern, phase);
    std::vector<std::uint8_t> sample;
    brp::media::SampleFrameGray(frame.pixels.data(), frame.width, frame.height,
                                sample);
    return sample;
}

bool Classify(brp::media::FrameContentClassifier& classifier,
              const std::vector<std::uint8_t>& sample, double now_ms,
              bool& near_duplicate) {
    return classifier.Classify(sample, now_ms, near_duplicate);
}

void Test30In60Repeats() {
    std::printf("30-in-60 repeats\n");
    brp::media::FrameContentClassifier classifier;
    const auto a = MakeSample(0, 0);
    const auto b = MakeSample(1, 0);
    const auto c = MakeSample(2, 0);
    bool is_near = false;
    double t = 0.0;
    Expect(!Classify(classifier, a, t, is_near), "first A is unique");
    t += 16.7;
    Expect(!Classify(classifier, a, t, is_near),
           "first repeat of A is kept (no cadence history)");
    t += 16.7;
    Expect(!Classify(classifier, b, t, is_near), "B is unique");
    t += 16.7;
    Expect(Classify(classifier, b, t, is_near), "second B is a duplicate");
    t += 16.7;
    Expect(!Classify(classifier, c, t, is_near), "C is unique");
    t += 16.7;
    Expect(Classify(classifier, c, t, is_near), "second C is a duplicate");
}

void TestStaticScene() {
    std::printf("Static 60 fps scene\n");
    brp::media::FrameContentClassifier classifier;
    const auto sample = MakeSample(3, 0);
    bool any_duplicate = false;
    for (int i = 0; i < 120; ++i) {
        bool is_near = false;
        if (Classify(classifier, sample, i * 16.7, is_near)) {
            any_duplicate = true;
        }
    }
    Expect(!any_duplicate, "120 identical static frames are all kept");
}

void TestRapidChanges() {
    std::printf("Rapid changes\n");
    brp::media::FrameContentClassifier classifier;
    const auto a = MakeSample(0, 0);
    const auto b = MakeSample(1, 0);
    bool any_duplicate = false;
    for (int i = 0; i < 40; ++i) {
        bool is_near = false;
        if (Classify(classifier, (i & 1) ? b : a, i * 16.7, is_near)) {
            any_duplicate = true;
        }
    }
    Expect(!any_duplicate, "alternating distinct frames are never dropped");
}

std::vector<std::uint8_t> AddNoise(const std::vector<std::uint8_t>& sample,
                                   int seed, int amplitude = 2) {
    std::vector<std::uint8_t> out = sample;
    for (std::size_t i = 0; i < out.size(); ++i) {
        // Sparse noise: real duplicates differ in only a few samples, not
        // every pixel. This keeps the SAD in the same range as the live
        // stream while leaving the broad similarity test true.
        if ((HashByte(static_cast<int>(i), seed, 0) & 63) != 0) {
            continue;
        }
        const int delta =
            static_cast<int>(HashByte(static_cast<int>(i), seed, 1) %
                             static_cast<unsigned>(2 * amplitude + 1)) -
            amplitude;
        out[i] = static_cast<std::uint8_t>(
            std::clamp(static_cast<int>(out[i]) + delta, 0, 255));
    }
    return out;
}

std::vector<std::uint8_t> PerturbBlock(
    const std::vector<std::uint8_t>& sample, int block_x, int block_y,
    int amount = 8) {
    std::vector<std::uint8_t> out = sample;
    for (int y = block_y; y < block_y + 8 && y < brp::media::kSampleSide; ++y) {
        for (int x = block_x; x < block_x + 8 && x < brp::media::kSampleSide;
             ++x) {
            const std::size_t i =
                static_cast<std::size_t>(y) * brp::media::kSampleSide + x;
            out[i] = static_cast<std::uint8_t>(
                std::clamp(static_cast<int>(out[i]) + amount, 0, 255));
        }
    }
    return out;
}

void TestLumaStrictCadence() {
    std::printf("Luma strict cadence\n");
    const auto a = MakeSample(3, 0);
    const auto a_noise = AddNoise(a, 1);
    const auto b = PerturbBlock(a, 24, 24);
    const auto b_noise = AddNoise(b, 2);
    const auto c = PerturbBlock(a, 40, 40);
    const auto c_noise = AddNoise(c, 3);
    const std::vector<std::uint8_t> frames[] = {a,     a_noise, b,
                                                b_noise, c,     c_noise};
    brp::media::FrameContentClassifier classifier;
    const bool expected[] = {false, false, false, true, false, true};
    for (int i = 0; i < 6; ++i) {
        bool is_near = false;
        const bool duplicate = classifier.Classify(
            frames[i], i * 16.7, is_near, true);
        const long long zero =
            i == 0 ? 0
                   : brp::media::frame_content_detail::SadMilli(
                         frames[i], frames[i - 1], 0, 0);
        const int changed =
            i == 0 ? 0
                   : brp::media::frame_content_detail::ChangedSamples(
                         frames[i], frames[i - 1]);
        std::printf("       strict frame %d zero=%lld changed=%d near=%d dup=%d\n",
                    i, zero, changed, is_near ? 1 : 0, duplicate ? 1 : 0);
        char message[160];
        std::snprintf(message, sizeof(message),
                      "strict luma frame %d is %s", i,
                      expected[i] ? "duplicate" : "unique");
        Expect(duplicate == expected[i], message);
    }
}

std::vector<std::uint8_t> ShiftSample(const std::vector<std::uint8_t>& sample,
                                      int dx) {
    std::vector<std::uint8_t> out(brp::media::kSampleCount);
    for (int y = 0; y < brp::media::kSampleSide; ++y) {
        for (int x = 0; x < brp::media::kSampleSide; ++x) {
            const int sx = std::clamp(x - dx, 0, brp::media::kSampleSide - 1);
            out[static_cast<std::size_t>(y) * brp::media::kSampleSide + x] =
                sample[static_cast<std::size_t>(y) * brp::media::kSampleSide +
                       sx];
        }
    }
    return out;
}

void TestClassifierEvidence() {
    std::printf("Classifier evidence\n");
    brp::media::FrameContentClassifier classifier;
    Expect(classifier.LastZero() == -1 && classifier.LastChanged() == -1,
           "fresh classifier has no comparison evidence");
    const auto a = MakeSample(0, 0);
    auto b = a;
    b[100] = static_cast<std::uint8_t>(b[100] + 1);
    bool is_near = false;
    Expect(!classifier.Classify(a, 0.0, is_near),
           "first sample is accepted without evidence");
    Expect(classifier.LastZero() == -1 && classifier.LastChanged() == -1,
           "first sample leaves evidence unavailable");
    classifier.Classify(a, 16.7, is_near);
    Expect(classifier.LastZero() == 0 && classifier.LastChanged() == 0,
           "identical samples report zero SAD and zero changed pixels");
    classifier.Classify(b, 33.4, is_near);
    const long long expected_zero =
        brp::media::frame_content_detail::SadMilli(b, a, 0, 0);
    const int expected_changed =
        brp::media::frame_content_detail::ChangedSamples(b, a);
    Expect(classifier.LastZero() == expected_zero,
           "zero evidence matches the comparison pass");
    Expect(classifier.LastChanged() == expected_changed,
           "changed evidence matches the comparison pass");
    const auto c = MakeSample(1, 0);
    classifier.Classify(c, 50.1, is_near);
    Expect(classifier.LastZero() ==
               brp::media::frame_content_detail::SadMilli(c, b, 0, 0),
           "zero evidence survives the broad-change early return");
    Expect(classifier.LastChanged() == -1,
           "changed evidence is explicitly unavailable when the early SAD gate returns");
    classifier.Reset();
    Expect(classifier.LastZero() == -1 && classifier.LastChanged() == -1,
           "reset clears comparison evidence");
    const std::vector<std::uint8_t> empty;
    Expect(!classifier.Classify(empty, 50.0, is_near),
           "invalid sample is rejected");
    Expect(classifier.LastZero() == -1 && classifier.LastChanged() == -1,
           "invalid sample leaves evidence unavailable");
}

void TestSlowPan() {
    std::printf("Slow pan\n");
    brp::media::FrameContentClassifier classifier;
    const auto base = MakeSample(3, 0);
    bool any_duplicate = false;
    for (int i = 0; i < 30; ++i) {
        bool is_near = false;
        if (Classify(classifier, ShiftSample(base, i), i * 16.7, is_near)) {
            any_duplicate = true;
        }
    }
    Expect(!any_duplicate, "a 1-pixel-per-frame pan is never dropped");
}

void TestIdenticalLookingDistinctFrames() {
    std::printf("Identical-looking distinct frames\n");
    brp::media::FrameContentClassifier classifier;
    const auto split_a = MakeSample(4, 0);
    const auto split_b = MakeSample(4, 1);
    bool is_near = false;
    Expect(!Classify(classifier, split_a, 0.0, is_near), "split A is unique");
    Expect(!Classify(classifier, split_b, 16.7, is_near),
           "inverted split B is not a duplicate");
    Expect(!is_near, "inverted split B is not even near-duplicate");
}

void TestHudOnlyRepeat() {
    std::printf("HUD-only repeat\n");
    brp::media::FrameContentClassifier classifier;
    const auto world_a = MakeSample(5, 0);
    const auto world_b = MakeSample(5, 1);
    const auto world_b_hud_a = MakeSample(6, 0);
    const auto world_b_hud_b = MakeSample(6, 1);
    bool is_near = false;
    Expect(!Classify(classifier, world_a, 0.0, is_near), "world A is unique");
    Expect(!Classify(classifier, world_b, 33.4, is_near), "world B is unique");
    Expect(Classify(classifier, world_b_hud_a, 50.1, is_near),
           "world B repeat with a new HUD is a duplicate");
    Expect(!Classify(classifier, world_b_hud_b, 66.8, is_near),
           "a third repeat is kept as a fail-safe");
}

void TestTimestampAnomalies() {
    std::printf("Timestamp anomalies\n");
    brp::media::FrameContentClassifier classifier;
    const auto a = MakeSample(0, 0);
    const auto b = MakeSample(1, 0);
    bool is_near = false;
    Expect(!Classify(classifier, a, 1000.0, is_near), "A at 1000 ms");
    Expect(!Classify(classifier, b, 1033.4, is_near), "B at 1033.4 ms");
    Expect(!Classify(classifier, b, 1020.0, is_near),
           "backwards timestamp cannot drop B");
    Expect(!Classify(classifier, b, 1050.1, is_near),
           "recovered timestamp still keeps B");
    Expect(!Classify(classifier, a, 5000.0, is_near),
           "large forward gap cannot drop A");
}

void TestResetAndMultiplierChange() {
    std::printf("Reset and multiplier changes\n");
    brp::media::FrameContentClassifier classifier;
    const auto a = MakeSample(0, 0);
    const auto b = MakeSample(1, 0);
    bool is_near = false;
    Expect(!Classify(classifier, a, 0.0, is_near), "A before reset");
    classifier.Reset();
    Expect(!Classify(classifier, a, 16.7, is_near),
           "first frame after reset is never dropped");

    brp::media::FrameContentClassifier cadence;
    Expect(!Classify(cadence, a, 0.0, is_near), "4x cadence A");
    Expect(!Classify(cadence, a, 16.7, is_near), "4x cadence A repeat kept");
    Expect(!Classify(cadence, b, 33.4, is_near), "4x cadence B");
    Expect(Classify(cadence, b, 50.1, is_near), "4x cadence B repeat dropped");
    // A live FG multiplier change does not restart the decoder; the cadence
    // classifier must keep working without stale state.
    Expect(!Classify(cadence, a, 66.8, is_near), "2x cadence A after change");
    Expect(Classify(cadence, a, 83.5, is_near),
           "2x cadence A repeat dropped after change");
}

bool CreateDevice(ID3D11Device** device, ID3D11DeviceContext** context) {
    const D3D_DRIVER_TYPE types[] = {D3D_DRIVER_TYPE_HARDWARE,
                                     D3D_DRIVER_TYPE_WARP};
    for (const D3D_DRIVER_TYPE type : types) {
        ID3D11Device* created = nullptr;
        ID3D11DeviceContext* created_context = nullptr;
        const HRESULT hr = D3D11CreateDevice(
            nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &created,
            nullptr, &created_context);
        if (SUCCEEDED(hr) && created && created_context) {
            *device = created;
            *context = created_context;
            return true;
        }
        if (created_context) {
            created_context->Release();
        }
        if (created) {
            created->Release();
        }
    }
    return false;
}

struct GpuTexture {
    ID3D11Texture2D* texture = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;

    ~GpuTexture() {
        if (srv) {
            srv->Release();
        }
        if (texture) {
            texture->Release();
        }
    }
};

bool UploadTexture(ID3D11Device* device, const RgbaFrame& frame,
                   GpuTexture& out) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(frame.width);
    desc.Height = static_cast<UINT>(frame.height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = frame.pixels.data();
    data.SysMemPitch = static_cast<UINT>(frame.width * 4);
    if (FAILED(device->CreateTexture2D(&desc, &data, &out.texture)) ||
        !out.texture) {
        return false;
    }
    return SUCCEEDED(
               device->CreateShaderResourceView(out.texture, nullptr, &out.srv)) &&
           out.srv != nullptr;
}

std::vector<std::uint8_t> MakeLuma(int width, int height, int pattern,
                                   int phase) {
    std::vector<std::uint8_t> luma(
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            std::uint8_t value = 0;
            switch (pattern) {
                case 0:
                    value = 40;
                    break;
                case 1:
                    value = 220;
                    break;
                case 2:
                    value = ((x / 16 + y / 16 + phase) & 1) ? 235 : 16;
                    break;
                case 3:
                    value = static_cast<std::uint8_t>(
                        (width > 1 ? (x * 180) / (width - 1) : 0) +
                        (height > 1 ? (y * 60) / (height - 1) : 0) + 8);
                    break;
                case 4:
                    value =
                        ((x < width / 2) ^ ((phase & 1) != 0)) ? 240 : 16;
                    break;
                default:
                    value = HashByte(x, y, phase);
                    break;
            }
            luma[static_cast<std::size_t>(y) * width + x] = value;
        }
    }
    return luma;
}

std::vector<std::uint8_t> CpuLumaSample(const std::vector<std::uint8_t>& luma,
                                        int width, int height) {
    std::vector<std::uint8_t> sample;
    brp::media::SampleFrameLuma(luma.data(), width, height, width, sample);
    return sample;
}

std::vector<std::uint8_t> CpuSample(const RgbaFrame& frame) {
    std::vector<std::uint8_t> sample;
    brp::media::SampleFrameGray(frame.pixels.data(), frame.width, frame.height,
                                sample);
    return sample;
}

std::vector<std::uint8_t> GpuSample(brp::media::GpuFrameSampler& sampler,
                                    ID3D11Device* device,
                                    ID3D11DeviceContext* context,
                                    const RgbaFrame& frame) {
    GpuTexture texture;
    if (!UploadTexture(device, frame, texture)) {
        return {};
    }
    std::vector<std::uint8_t> sample;
    if (!sampler.Sample(device, context, texture.srv, frame.width, frame.height,
                        sample)) {
        return {};
    }
    return sample;
}

bool UploadLumaTexture(ID3D11Device* device,
                       const std::vector<std::uint8_t>& luma, int width,
                       int height, GpuTexture& out) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = luma.data();
    data.SysMemPitch = static_cast<UINT>(width);
    if (FAILED(device->CreateTexture2D(&desc, &data, &out.texture)) ||
        !out.texture) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D11Device3> device3;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device3)))) {
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC1 sd{};
    sd.Format = DXGI_FORMAT_R8_UNORM;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray.MostDetailedMip = 0;
    sd.Texture2DArray.MipLevels = 1;
    sd.Texture2DArray.FirstArraySlice = 0;
    sd.Texture2DArray.ArraySize = 1;
    sd.Texture2DArray.PlaneSlice = 0;
    ID3D11ShaderResourceView1* srv1 = nullptr;
    if (FAILED(device3->CreateShaderResourceView1(out.texture, &sd, &srv1)) ||
        !srv1) {
        return false;
    }
    out.srv = srv1;
    return true;
}

bool UploadLumaArray(ID3D11Device* device,
                     const std::vector<std::vector<std::uint8_t>>& slices,
                     int width, int height, int first_slice,
                     GpuTexture& out) {
    if (slices.empty()) {
        return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = static_cast<UINT>(slices.size());
    desc.Format = DXGI_FORMAT_R8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<D3D11_SUBRESOURCE_DATA> data(slices.size());
    for (std::size_t i = 0; i < slices.size(); ++i) {
        data[i].pSysMem = slices[i].data();
        data[i].SysMemPitch = static_cast<UINT>(width);
    }
    if (FAILED(device->CreateTexture2D(&desc, data.data(), &out.texture)) ||
        !out.texture) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D11Device3> device3;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device3)))) {
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC1 sd{};
    sd.Format = DXGI_FORMAT_R8_UNORM;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray.MostDetailedMip = 0;
    sd.Texture2DArray.MipLevels = 1;
    sd.Texture2DArray.FirstArraySlice = static_cast<UINT>(first_slice);
    sd.Texture2DArray.ArraySize = 1;
    sd.Texture2DArray.PlaneSlice = 0;
    ID3D11ShaderResourceView1* srv1 = nullptr;
    if (FAILED(device3->CreateShaderResourceView1(out.texture, &sd, &srv1)) ||
        !srv1) {
        return false;
    }
    out.srv = srv1;
    return true;
}

std::vector<std::uint8_t> GpuLumaSample(brp::media::GpuFrameSampler& sampler,
                                        ID3D11Device* device,
                                        ID3D11DeviceContext* context,
                                        const std::vector<std::uint8_t>& luma,
                                        int width, int height) {
    GpuTexture texture;
    if (!UploadLumaTexture(device, luma, width, height, texture)) {
        return {};
    }
    std::vector<std::uint8_t> sample;
    if (!sampler.Sample(device, context, texture.srv, width, height, sample,
                        true)) {
        return {};
    }
    return sample;
}

void TestGpuCpuConsistency(ID3D11Device* device,
                           ID3D11DeviceContext* context) {
    std::printf("GPU/CPU sample consistency\n");
    brp::media::GpuFrameSampler sampler;
    struct Case {
        int width;
        int height;
        int pattern;
        int phase;
    };
    const Case cases[] = {
        {64, 64, 0, 0},       {128, 72, 3, 0},     {320, 180, 2, 1},
        {1280, 720, 3, 0},    {1919, 1079, 3, 2},  {1920, 1080, 2, 0},
        {1, 1, 0, 0},         {17, 13, 3, 1},
    };
    for (const Case& c : cases) {
        const RgbaFrame frame = MakeFrame(c.width, c.height, c.pattern, c.phase);
        const auto cpu = CpuSample(frame);
        const auto gpu = GpuSample(sampler, device, context, frame);
        bool same = gpu.size() == cpu.size();
        int first_diff = -1;
        if (same) {
            for (std::size_t i = 0; i < cpu.size(); ++i) {
                if (cpu[i] != gpu[i]) {
                    same = false;
                    first_diff = static_cast<int>(i);
                    break;
                }
            }
        }
        char message[160];
        std::snprintf(message, sizeof(message),
                      "%dx%d pattern %d matches CPU sample", c.width, c.height,
                      c.pattern);
        Expect(same, message);
        if (!same && first_diff >= 0) {
            std::printf("       first difference at %d: cpu=%u gpu=%u\n",
                        first_diff, static_cast<unsigned>(cpu[first_diff]),
                        static_cast<unsigned>(gpu[first_diff]));
        }
    }
}

bool HasDevice3(ID3D11Device* device) {
    Microsoft::WRL::ComPtr<ID3D11Device3> device3;
    return device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device3)));
}

void TestGpuLumaConsistency(ID3D11Device* device,
                            ID3D11DeviceContext* context) {
    std::printf("GPU/CPU luma consistency\n");
    if (!HasDevice3(device)) {
        std::printf("  skip: ID3D11Device3 is unavailable\n");
        ++g_gpu_skips;
        return;
    }
    brp::media::GpuFrameSampler sampler;
    struct Case {
        int width;
        int height;
        int pattern;
        int phase;
    };
    const Case cases[] = {
        {64, 64, 0, 0},      {320, 180, 2, 1},   {1280, 720, 3, 0},
        {1919, 1079, 3, 2},  {1920, 1080, 2, 0}, {1, 1, 0, 0},
        {17, 13, 3, 1},
    };
    for (const Case& c : cases) {
        const auto luma = MakeLuma(c.width, c.height, c.pattern, c.phase);
        const auto cpu = CpuLumaSample(luma, c.width, c.height);
        const auto gpu = GpuLumaSample(sampler, device, context, luma, c.width,
                                       c.height);
        bool same = gpu.size() == cpu.size();
        int first_diff = -1;
        if (same) {
            for (std::size_t i = 0; i < cpu.size(); ++i) {
                if (cpu[i] != gpu[i]) {
                    same = false;
                    first_diff = static_cast<int>(i);
                    break;
                }
            }
        }
        char message[160];
        std::snprintf(message, sizeof(message),
                      "%dx%d luma pattern %d matches CPU sample", c.width,
                      c.height, c.pattern);
        Expect(same, message);
        if (!same && first_diff >= 0) {
            std::printf("       first difference at %d: cpu=%u gpu=%u\n",
                        first_diff, static_cast<unsigned>(cpu[first_diff]),
                        static_cast<unsigned>(gpu[first_diff]));
        }
    }

    {
        const auto luma = MakeLuma(320, 180, 2, 0);
        const auto expected = CpuLumaSample(luma, 320, 180);
        bool reuse_ok = true;
        for (int i = 0; i < 20; ++i) {
            reuse_ok = (GpuLumaSample(sampler, device, context, luma, 320, 180) ==
                        expected) &&
                       reuse_ok;
        }
        Expect(reuse_ok, "repeated luma sampling reuses the pipeline");
    }

    {
        // The live NV12 texture is an array; the SRV must select the decoded
        // frame's slice, not always slice 0.
        const int w = 64;
        const int h = 64;
        const auto slice0 = MakeLuma(w, h, 0, 0);
        const auto slice1 = MakeLuma(w, h, 1, 0);
        const std::vector<std::vector<std::uint8_t>> slices = {slice0, slice1};
        GpuTexture array_texture;
        if (UploadLumaArray(device, slices, w, h, 1, array_texture)) {
            std::vector<std::uint8_t> sample;
            const bool ok = sampler.Sample(device, context, array_texture.srv, w,
                                           h, sample, true);
            Expect(ok && sample == CpuLumaSample(slice1, w, h),
                   "array SRV samples the selected luma slice");
        } else {
            Expect(false, "multi-slice luma texture creation");
        }
    }

    const int width = 320;
    const int height = 180;
    const auto a = MakeLuma(width, height, 0, 0);
    const auto b = MakeLuma(width, height, 1, 0);
    const auto c = MakeLuma(width, height, 2, 0);
    const std::vector<std::uint8_t> frames[] = {a, a, b, b, c, c};
    brp::media::FrameContentClassifier cpu_classifier;
    brp::media::FrameContentClassifier gpu_classifier;
    const bool expected[] = {false, false, false, true, false, true};
    for (int i = 0; i < 6; ++i) {
        const auto cpu_sample = CpuLumaSample(frames[i], width, height);
        const auto gpu_sample =
            GpuLumaSample(sampler, device, context, frames[i], width, height);
        bool cpu_near = false;
        bool gpu_near = false;
        const bool cpu_duplicate =
            cpu_classifier.Classify(cpu_sample, i * 16.7, cpu_near);
        const bool gpu_duplicate =
            gpu_classifier.Classify(gpu_sample, i * 16.7, gpu_near);
        char message[160];
        std::snprintf(message, sizeof(message),
                      "luma frame %d classification matches CPU path", i);
        Expect(cpu_duplicate == gpu_duplicate && cpu_near == gpu_near, message);
        std::snprintf(message, sizeof(message),
                      "luma frame %d duplicate decision is %s", i,
                      expected[i] ? "duplicate" : "unique");
        Expect(gpu_duplicate == expected[i], message);
    }
}

void TestGpuSampleCost(ID3D11Device* device, ID3D11DeviceContext* context) {
    std::printf("GPU sample cost\n");
    const RgbaFrame frame = MakeFrame(1920, 1080, 3, 0);
    GpuTexture texture;
    if (!UploadTexture(device, frame, texture)) {
        Expect(false, "1920x1080 test texture creation");
        return;
    }
    brp::media::GpuFrameSampler sampler;
    std::vector<std::uint8_t> sample;
    for (int i = 0; i < 5; ++i) {
        sampler.Sample(device, context, texture.srv, frame.width, frame.height,
                       sample);
    }
    constexpr int kIterations = 200;
    const auto gpu_start = std::chrono::steady_clock::now();
    bool ok = true;
    for (int i = 0; i < kIterations; ++i) {
        ok = sampler.Sample(device, context, texture.srv, frame.width,
                            frame.height, sample) &&
             ok;
    }
    const auto gpu_end = std::chrono::steady_clock::now();
    Expect(ok, "200 repeated 1080p GPU samples succeed");

    std::vector<std::uint8_t> cpu_sample;
    const auto cpu_start = std::chrono::steady_clock::now();
    for (int i = 0; i < kIterations; ++i) {
        brp::media::SampleFrameGray(frame.pixels.data(), frame.width,
                                    frame.height, cpu_sample);
    }
    const auto cpu_end = std::chrono::steady_clock::now();
    const double gpu_ms =
        std::chrono::duration<double, std::milli>(gpu_end - gpu_start).count() /
        kIterations;
    const double cpu_ms =
        std::chrono::duration<double, std::milli>(cpu_end - cpu_start).count() /
        kIterations;
    std::printf("   GPU RGBA 1920x1080: %.3f ms/frame; CPU sample: %.4f ms/frame\n",
                gpu_ms, cpu_ms);

    const auto luma = MakeLuma(1920, 1080, 3, 0);
    GpuTexture luma_texture;
    if (!HasDevice3(device)) {
        std::printf("  skip: ID3D11Device3 is unavailable\n");
        ++g_gpu_skips;
    } else if (UploadLumaTexture(device, luma, 1920, 1080, luma_texture)) {
        std::vector<std::uint8_t> luma_sample;
        for (int i = 0; i < 5; ++i) {
            sampler.Sample(device, context, luma_texture.srv, 1920, 1080,
                           luma_sample, true);
        }
        const auto luma_start = std::chrono::steady_clock::now();
        bool luma_ok = true;
        for (int i = 0; i < kIterations; ++i) {
            luma_ok = sampler.Sample(device, context, luma_texture.srv, 1920,
                                     1080, luma_sample, true) &&
                      luma_ok;
        }
        const auto luma_end = std::chrono::steady_clock::now();
        const double luma_ms =
            std::chrono::duration<double, std::milli>(luma_end - luma_start)
                .count() /
            kIterations;
        Expect(luma_ok, "200 repeated 1080p luma samples succeed");
        std::printf("   GPU luma 1920x1080: %.3f ms/frame\n", luma_ms);
    } else {
        Expect(false, "1920x1080 luma texture creation");
    }
}

void TestGpuSamplerReuse(ID3D11Device* device, ID3D11DeviceContext* context) {
    std::printf("GPU sampler reuse\n");
    brp::media::GpuFrameSampler sampler;
    const RgbaFrame small_frame = MakeFrame(160, 90, 3, 0);
    const RgbaFrame large_frame = MakeFrame(320, 180, 2, 1);
    const auto small_expected = CpuSample(small_frame);
    const auto large_expected = CpuSample(large_frame);
    for (int i = 0; i < 20; ++i) {
        const bool use_small = (i % 2) == 0;
        const auto& frame = use_small ? small_frame : large_frame;
        const auto& expected = use_small ? small_expected : large_expected;
        const auto actual = GpuSample(sampler, device, context, frame);
        Expect(actual == expected,
               "alternating textures reuse the sampler pipeline");
    }
    sampler.Release();
    const auto after_release = GpuSample(sampler, device, context, large_frame);
    Expect(after_release == large_expected,
           "sampler works after explicit release");
    Expect(!sampler.failed(), "sampler reports healthy after release");
}

void TestGpuClassifierConsistency(ID3D11Device* device,
                                  ID3D11DeviceContext* context) {
    std::printf("GPU/CPU classifier consistency\n");
    brp::media::GpuFrameSampler sampler;
    const RgbaFrame a = MakeFrame(320, 180, 0, 0);
    const RgbaFrame b = MakeFrame(320, 180, 1, 0);
    const RgbaFrame c = MakeFrame(320, 180, 2, 0);
    const RgbaFrame frames[] = {a, a, b, b, c, c};
    brp::media::FrameContentClassifier cpu_classifier;
    brp::media::FrameContentClassifier gpu_classifier;
    const bool expected[] = {false, false, false, true, false, true};
    for (int i = 0; i < 6; ++i) {
        const auto cpu_sample = CpuSample(frames[i]);
        const auto gpu_sample = GpuSample(sampler, device, context, frames[i]);
        bool cpu_near = false;
        bool gpu_near = false;
        const bool cpu_duplicate =
            cpu_classifier.Classify(cpu_sample, i * 16.7, cpu_near);
        const bool gpu_duplicate =
            gpu_classifier.Classify(gpu_sample, i * 16.7, gpu_near);
        char message[160];
        std::snprintf(message, sizeof(message),
                      "frame %d classification matches CPU path", i);
        Expect(cpu_duplicate == gpu_duplicate && cpu_near == gpu_near, message);
        std::snprintf(message, sizeof(message),
                      "frame %d duplicate decision is %s", i,
                      expected[i] ? "duplicate" : "unique");
        Expect(gpu_duplicate == expected[i], message);
    }
}

void TestGpuFailSafe() {
    std::printf("GPU fail-safe\n");
    brp::media::GpuFrameSampler sampler;
    std::vector<std::uint8_t> sample;
    Expect(!sampler.Sample(nullptr, nullptr, nullptr, 1920, 1080, sample),
           "null GPU inputs return false");
    Expect(!sampler.failed(),
           "invalid arguments do not latch a permanent pipeline failure");
}

void RunGpuTests() {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    if (!CreateDevice(&device, &context)) {
        std::printf("GPU tests skipped: no D3D11 device\n");
        ++g_gpu_skips;
        return;
    }
    TestGpuCpuConsistency(device, context);
    TestGpuLumaConsistency(device, context);
    TestGpuSampleCost(device, context);
    TestGpuSamplerReuse(device, context);
    TestGpuClassifierConsistency(device, context);
    TestGpuFailSafe();
    context->Release();
    device->Release();
}

}  // namespace

int main() {
    Test30In60Repeats();
    TestStaticScene();
    TestRapidChanges();
    TestSlowPan();
    TestClassifierEvidence();
    TestLumaStrictCadence();
    TestIdenticalLookingDistinctFrames();
    TestHudOnlyRepeat();
    TestTimestampAnomalies();
    TestResetAndMultiplierChange();
    RunGpuTests();
    if (g_failures == 0) {
        std::printf("PASS (%d GPU test group(s) skipped)\n", g_gpu_skips);
        return 0;
    }
    std::printf("FAIL: %d failure(s)\n", g_failures);
    return 1;
}
