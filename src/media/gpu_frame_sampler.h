#pragma once

#include <cstdint>
#include <vector>

namespace brp::media {

// Extracts a 64x64 content signature from an RGBA or R8 D3D11 shader resource
// view. The compute shader writes a 64x64 R8 texture; only 4 KB is copied back
// to the CPU, never the full frame. The sampler is bound to one device and
// lazily compiles its shader; a device change or an explicit Release()
// recreates the pipeline.
//
// Failure is always fail-safe: Sample() returns false and the caller must keep
// the frame (duplicate=false) instead of guessing.
class GpuFrameSampler {
public:
    GpuFrameSampler() = default;
    ~GpuFrameSampler();

    GpuFrameSampler(const GpuFrameSampler&) = delete;
    GpuFrameSampler& operator=(const GpuFrameSampler&) = delete;

    // luma=false samples RGBA and applies the same grey weights as
    // SampleFrameGray(); luma=true reads the R channel of an R8 luma SRV.
    bool Sample(void* device, void* context, void* srv, int width, int height,
                std::vector<std::uint8_t>& out, bool luma = false);
    void Release();
    bool failed() const { return failed_; }

private:
    bool EnsurePipeline(void* device);
    void DestroyObjects();

    void* device_ = nullptr;
    void* shader_ = nullptr;
    void* params_ = nullptr;
    void* texture_ = nullptr;
    void* uav_ = nullptr;
    void* stage_ = nullptr;
    bool failed_ = false;
};

}  // namespace brp::media
