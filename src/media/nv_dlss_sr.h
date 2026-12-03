#pragma once

#include <windows.h>

#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace brp::media {

// NVIDIA DLSS Super Resolution on D3D12, using Magpie's captured-colour
// contract: the decoded 1080p frame is the colour input, depth and motion
// vectors are zero, and history is reset every frame so a 2D video stream does
// not ghost. The feature writes directly at the render target size.
class NvDlssSr {
public:
    struct Frame {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    };

    NvDlssSr();
    ~NvDlssSr();

    NvDlssSr(const NvDlssSr&) = delete;
    NvDlssSr& operator=(const NvDlssSr&) = delete;

    // Loads nvngx_dlss.dll and the NGX D3D12 core. Safe to call once.
    bool LoadRuntime(const std::wstring& directory, std::string& detail);

    // NVIDIA quality modes, in NGX enum order.
    enum PerfQuality {
        MaxPerf = 0,
        Balanced = 1,
        MaxQuality = 2,
        UltraPerformance = 3,
        UltraQuality = 4,
        Dlaa = 5,
    };

    // Creates the D3D12 feature and its shared textures. Re-initializes when
    // the geometry, preset or quality changes.
    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context, int in_width,
                    int in_height, int out_width, int out_height, int preset, int quality,
                    std::string& detail);
    // True when the live feature already has exactly this configuration. Lets
    // the reconnect path reuse SR without recreating its shared outputs.
    bool Matches(int in_width, int in_height, int out_width, int out_height, int preset,
                 int quality) const;

    // Copies the last SR output back to CPU RGBA (target resolution). Waits for
    // the submission that is still in flight first.
    bool Readback(std::vector<uint8_t>& out, std::string& detail);
    // synchronous=true waits for the evaluation just submitted and returns its
    // output (one source frame less latency). false returns the previous
    // completed output and overlaps the GPU work with the display interval.
    bool Process(const uint8_t* rgba, int width, int height, Frame& out, std::string& detail,
                 bool synchronous = false);
    // Zero-CPU-copy path: open the decoder's shared RGBA texture and producer
    // fence, wait on the GPU, copy into the NGX input texture, and evaluate.
    // The caller must keep the source texture/fence alive until the returned
    // frame is consumed (the worker does this through the decoder lease).
    bool ProcessShared(HANDLE texture, HANDLE fence, std::uint64_t fence_value,
                       int width, int height, Frame& out, std::string& detail,
                       bool synchronous = false);

    bool runtime_loaded() const { return runtime_loaded_; }
    bool ready() const { return feature_ != nullptr; }
    double last_ms() const { return last_ms_; }
    // NT shared handle for the last returned DX11 output texture. The DX12
    // surface opens it and samples it without a readback.
    HANDLE SharedHandle() const;
    // Stable per-slot NT handles and current slot, for a process-isolated
    // consumer. Valid until Shutdown().
    HANDLE output_handle(int slot) const;
    int output_slot_count() const { return kOutputSlots; }
    int last_output_slot() const { return last_output_slot_; }
    // The D3D12 device NGX was initialized with. Native DLSS-G must run on the
    // same device; a second NGX Init with another device is rejected.
    ID3D12Device* device12() const { return device12_.Get(); }
    int SharedWidth() const { return out_width_; }
    int SharedHeight() const { return out_height_; }
    int in_width() const { return in_width_; }
    int in_height() const { return in_height_; }
    int out_width() const { return out_width_; }
    int out_height() const { return out_height_; }
    const std::string& status() const { return status_; }
    // Veyla-owned D3D11/D3D12 texture bytes for this feature (NGX-internal
    // allocations are not included).
    std::uint64_t resource_bytes() const;

    void Shutdown();

private:
    struct Api;

    bool EnsureDevice(std::string& detail);
    bool EnsureCore(std::string& detail);
    bool CreateTextures(int in_width, int in_height, int out_width, int out_height,
                        std::string& detail);
    bool ClearGuides(std::string& detail);
    bool CreateFeature(int preset, int quality, std::string& detail);
    bool EvaluateInput(int slot, Frame& out, std::string& detail, bool synchronous);
    bool Submit();
    bool WaitPending(std::string& detail);
    bool ReadbackSlot(int slot, std::vector<uint8_t>& out, std::string& detail);
    std::string ErrorText(int result) const;
    void ClearSharedCache();

    bool runtime_loaded_ = false;
    bool device_ready_ = false;
    bool core_ready_ = false;
    bool initialized_ = false;
    void* feature_ = nullptr;
    void* parameters_ = nullptr;
    int in_width_ = 0;
    int in_height_ = 0;
    int out_width_ = 0;
    int out_height_ = 0;
    int preset_ = -1;
    int quality_ = -1;
    double last_ms_ = 0.0;
    std::string status_;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11Device1> device1_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11Device5> device5_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context4_;
    Microsoft::WRL::ComPtr<ID3D12Device> device12_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence12_;
    Microsoft::WRL::ComPtr<ID3D12Resource> motion12_;
    Microsoft::WRL::ComPtr<ID3D12Resource> depth12_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> guide_heap_;
    uint64_t fence_value_ = 0;
    HANDLE wait_event_ = nullptr;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> input11_;
    Microsoft::WRL::ComPtr<ID3D12Resource> input12_;
    static constexpr int kOutputSlots = 2;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output11_[kOutputSlots];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> output_srv_[kOutputSlots];
    HANDLE output_handles_[kOutputSlots] = {nullptr, nullptr};
    Microsoft::WRL::ComPtr<ID3D12Resource> output12_[kOutputSlots];
    int output_slot_ = 0;
    int last_output_slot_ = 0;
    int pending_slot_ = 0;
    uint64_t pending_value_ = 0;
    bool have_pending_ = false;
    bool have_output_ = false;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output_staging_;

    Microsoft::WRL::ComPtr<ID3D11Fence> fence11_;
    // Keep the imported decoder resources alive until the queued copy and NGX
    // evaluation finish. Released by WaitPending().
    Microsoft::WRL::ComPtr<ID3D11Texture2D> shared_input_keepalive_;
    Microsoft::WRL::ComPtr<ID3D11Fence> shared_fence_keepalive_;
    struct SharedTextureEntry {
        HANDLE handle = nullptr;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        int width = 0;
        int height = 0;
        std::uint64_t last_used = 0;
    };
    struct SharedFenceEntry {
        HANDLE handle = nullptr;
        Microsoft::WRL::ComPtr<ID3D11Fence> fence;
        std::uint64_t last_used = 0;
    };
    // Opening a cross-process NT handle every frame is measurable at 4K and
    // some drivers reject repeated opens while a video processor still owns
    // the texture. Keep a small identity-checked cache; CompareObjectHandles
    // distinguishes a recycled handle value from the same resource.
    std::vector<SharedTextureEntry> shared_texture_cache_;
    std::vector<SharedFenceEntry> shared_fence_cache_;

    std::unique_ptr<Api> api_;
};

}  // namespace brp::media
