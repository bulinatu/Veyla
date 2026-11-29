#pragma once

#include <windows.h>

#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace brp::media {

// AMD FidelityFX Frame Generation (FSR 3 frame interpolation) on D3D12.
//
// This is deliberately separate from the NVIDIA DLSS-G path: it owns its own
// D3D12 device, command queue, history and output ring. The shell's pacer only
// sees the same kind of shared output handles it already knows how to present.
// The input is the shared RGBA output of AmdFsr (FSR SR), so FSR-G can never be
// paired with DLSS SR.
class AmdFsrFg {
public:
    struct Frame {
        HANDLE shared = nullptr;
        bool generated = false;
        int set = 0;
    };

    AmdFsrFg();
    ~AmdFsrFg();

    AmdFsrFg(const AmdFsrFg&) = delete;
    AmdFsrFg& operator=(const AmdFsrFg&) = delete;

    // directory contains amd_fidelityfx_loader_dx12.dll and
    // amd_fidelityfx_framegeneration_dx12.dll.
    bool Start(ID3D11Device* device, const std::wstring& directory, int width,
               int height, std::string& detail);
    void Stop();

    // The current FSR SR shared texture. Frames() always contains the real
    // frame first and, after the first frame, the generated one.
    bool ProcessShared(HANDLE sr_handle, int width, int height, bool reset,
                       std::string& detail);

    // Global screen-space motion in display pixels (current minus previous).
    // FSR frame generation needs a motion field; a video has no engine MVs, so
    // the shell's cheap global estimator feeds this.
    void SetGlobalMotion(float dx, float dy) {
        motion_x_ = dx;
        motion_y_ = dy;
    }
    void SetFrameTime(float milliseconds) {
        frame_time_ms_ = milliseconds > 0.0f ? milliseconds : 16.67f;
    }

    const std::vector<Frame>& Frames() const { return frames_; }
    int requested_multiplier() const { return 2; }
    int effective_multiplier() const { return 2; }
    int actual_generated() const { return generated_; }
    int max_multiplier() const { return 2; }
    int next_output_set() const { return output_set_; }
    bool interpolation_enabled() const { return interpolation_ok_; }
    double last_ms() const { return last_ms_; }
    const std::string& status() const { return status_; }
    int width() const { return width_; }
    int height() const { return height_; }

private:
    struct Api;
    struct SharedInput {
        HANDLE handle = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    };

    bool LoadRuntime(std::string& detail);
    bool EnsureDevice(std::string& detail);
    bool CreateContext(std::string& detail);
    bool CreateResources(std::string& detail);
    bool ClearGuides(std::string& detail);
    bool Submit(std::string& detail);
    bool Wait(std::string& detail);
    ID3D12Resource* OpenInput(HANDLE handle, std::string& detail);

    bool runtime_loaded_ = false;
    bool ready_ = false;
    int width_ = 0;
    int height_ = 0;
    int generated_ = 0;
    bool interpolation_ok_ = true;
    int output_set_ = 0;
    std::uint64_t frame_id_ = 0;
    double last_ms_ = 0.0;
    std::string status_;
    std::wstring runtime_dir_;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D12Device> device12_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    UINT64 fence_value_ = 0;
    UINT64 submitted_ = 0;
    HANDLE fence_event_ = nullptr;

    Microsoft::WRL::ComPtr<ID3D12Resource> depth_;
    Microsoft::WRL::ComPtr<ID3D12Resource> motion_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> guide_heap_;
    D3D12_CPU_DESCRIPTOR_HANDLE motion_cpu_{};
    D3D12_GPU_DESCRIPTOR_HANDLE motion_gpu_{};
    float motion_x_ = 0.0f;
    float motion_y_ = 0.0f;
    float frame_time_ms_ = 16.67f;
    std::vector<SharedInput> inputs_;

    // The pacer keeps one pair in flight, so one output set is enough and
    // avoids churning the surface's small shared-handle cache.
    static constexpr int kSets = 1;
    Microsoft::WRL::ComPtr<ID3D12Resource> real_[kSets];
    Microsoft::WRL::ComPtr<ID3D12Resource> generated_tex_[kSets];
    HANDLE real_handle_[kSets] = {};
    HANDLE generated_handle_[kSets] = {};

    std::vector<Frame> frames_;
    void* context_ = nullptr;
    std::unique_ptr<Api> api_;
};

}  // namespace brp::media
