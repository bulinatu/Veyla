#pragma once

#include "diagnostics/frame_diag.h"

#include <windows.h>

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace brp {

// Pure Direct3D 12 video surface for the Watch window.
//
// The D3D11 Presenter stays with the shell and the legacy UI. This class is
// the stream path: a native DX12 swapchain, a DX12 queue and DX12 textures end
// to end, so DLSS/FSR/frame generation can run in-process without a worker
// process, an injected proxy or a second topmost window.
//
// Decoding may still be D3D11VA. A decoded frame arrives either as packed RGBA
// (uploaded once) or as an NT shared handle from the decoder or an AI stage.
class Dx12Video {
public:
    Dx12Video() = default;
    ~Dx12Video();

    Dx12Video(const Dx12Video&) = delete;
    Dx12Video& operator=(const Dx12Video&) = delete;

    bool Init(HWND hwnd, int width, int height, ID3D11Device* decode_device,
              std::string& detail);
    // Resizes the window/client area. When a fixed render target is active the
    // swapchain keeps that target size and DXGI fits it to the client area.
    bool Resize(int width, int height);

    // Internal presentation target. 0,0 follows the client area; a supported
    // 1080p/1440p/2160p target renders the swapchain at that size and lets
    // DXGI fit it to the window. Applied live; waits for the last submission.
    bool SetRenderTarget(int width, int height);
    int render_target_width() const { return render_target_w_; }
    int render_target_height() const { return render_target_h_; }

    // Contrast-adaptive sharpening strength, 0..100. Applied to the video
    // image in the same fullscreen pass as scaling; live and allocation-free.
    void SetSharpening(int percent);
    int sharpen_percent() const { return sharpen_percent_; }

    // Packed RGBA8 at `width` x `height`. The current stream path is SDR;
    // `pq` is accepted so the HDR hand-off can be added without changing the
    // call sites.
    bool DrawCpu(const std::uint8_t* rgba, int width, int height, bool pq);

    // A DX12 texture shared from another device (NT handle). The producer must
    // have transitioned it to COMMON. When producer_fence/value are supplied,
    // the DX12 queue waits for that signal before sampling the texture. The
    // optional lease keeps the producer slot alive until this queue's fence
    // confirms the read completed; PollResourceRetirement() releases finished
    // leases without blocking.
    bool DrawShared(HANDLE shared, int width, int height, bool pq,
                    HANDLE producer_fence = nullptr,
                    std::uint64_t producer_value = 0,
                    std::shared_ptr<void> lease = {});

    // Non-blocking retirement of shared-texture leases whose consumer fence has
    // completed. Call once per presentation-loop iteration.
    void PollResourceRetirement();

    // A texture owned by this device.
    bool DrawTexture(ID3D12Resource* texture, int width, int height);

    bool Present(bool vsync);
    bool WaitForFrame(DWORD timeout_ms);
    // Drop opened NT handles after an upscaler/generator reinitializes. The
    // numeric HANDLE value can be reused by the producer, and the old
    // ID3D12Resource would then show a stale frame forever. Waits for the
    // last submitted command list before releasing anything.
    void ResetSharedCache();

    // Debug: copies the just-drawn backbuffer to a 32-bit BMP. Call between a
    // Draw* call and Present.
    bool CaptureToBmp(const char* path);

    bool ready() const { return swapchain_ != nullptr; }
    bool device_lost() const { return device_lost_; }
    bool has_frame() const { return has_frame_; }
    int width() const { return width_; }
    int height() const { return height_; }

    // Shared-handle cache counters. A stable ring should produce one miss per
    // distinct producer handle and no evictions after the warm-up round.
    unsigned long long shared_cache_hits() const { return shared_cache_hits_; }
    unsigned long long shared_cache_misses() const { return shared_cache_misses_; }
    unsigned long long shared_cache_evictions() const {
        return shared_cache_evictions_;
    }

    ID3D12Device* device() const { return device_.Get(); }
    ID3D12CommandQueue* queue() const { return queue_.Get(); }
    IDXGISwapChain3* swapchain() const { return swapchain_.Get(); }

    // Number of display refreshes that repeated the current picture because
    // no new frame was presented. This is a refresh-hold count, not a count of
    // dropped or lost source frames.
    unsigned long long refresh_holds() const { return refresh_holds_; }
    UINT present_refresh_count() const { return last_refresh_; }
    bool present_stats_available() const { return have_stats_; }
    double present_lag_ms() const { return present_lag_ms_; }
    int present_queue() const { return present_queue_; }

    // Phase 1.3 diagnostics: appended only when BRP_FRAME_DIAG is enabled (the
    // default). Reset() rebaselines the session histograms.
    const brp::diag::PresenterDiag& diag() const { return diag_; }
    void ResetDiag() { diag_.Reset(); }

    const std::string& status() const { return status_; }
    const std::string& shader_model() const { return shader_model_; }

private:
    bool CreateDevice(ID3D11Device* decode_device, std::string& detail);
    bool CreateSwapchain(std::string& detail);
    bool CreatePipeline(std::string& detail);
    bool CreateRtvHeap(std::string& detail);
    bool EnsureSource(int width, int height, std::string& detail);
    bool OpenShared(HANDLE handle, std::string& detail);
    bool OpenSharedFence(HANDLE handle, ID3D12Fence** fence, std::string& detail);
    void ReleaseShared();

    bool BeginFrame(bool clear);
    void DrawFullscreen(ID3D12Resource* source, int width, int height,
                        float sharpen);
    bool EndFrame();
    void WaitGpu();
    void UpdatePresentStats();

    HWND hwnd_ = nullptr;
    // width_/height_ are the current swapchain size. window_* are the client
    // area: they differ while a fixed render target is active.
    int width_ = 0;
    int height_ = 0;
    int window_width_ = 0;
    int window_height_ = 0;
    int render_target_w_ = 0;
    int render_target_h_ = 0;
    int sharpen_percent_ = 0;
    bool device_lost_ = false;
    bool has_frame_ = false;
    bool tearing_ = false;
    bool waitable_ = false;
    HANDLE frame_waitable_ = nullptr;
    std::string status_;
    std::string shader_model_;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    UINT64 fence_value_ = 0;
    UINT64 submitted_value_ = 0;
    HANDLE fence_event_ = nullptr;

    Microsoft::WRL::ComPtr<IDXGISwapChain3> swapchain_;
    Microsoft::WRL::ComPtr<ID3D12Resource> backbuffers_[3];
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    UINT rtv_stride_ = 0;
    UINT buffer_count_ = 2;
    UINT swapchain_flags_ = 0;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_signature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv_heap_;
    UINT srv_stride_ = 0;

    Microsoft::WRL::ComPtr<ID3D12Resource> source_;
    int source_w_ = 0;
    int source_h_ = 0;
    bool source_drawn_ = false;
    Microsoft::WRL::ComPtr<ID3D12Resource> upload_;
    std::uint8_t* upload_ptr_ = nullptr;

    // The real/generated frames and the SR rotation hand us a few stable
    // handles; keep their D3D12 views instead of reopening every frame.
    struct SharedSource {
        HANDLE handle = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    };
    std::vector<SharedSource> shared_sources_;
    Microsoft::WRL::ComPtr<ID3D12Resource> shared_resource_;
    struct SharedFence {
        HANDLE handle = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    };
    std::vector<SharedFence> shared_fences_;
    struct PendingLease {
        std::shared_ptr<void> lease;
        std::uint64_t fence_value = 0;
    };
    std::vector<PendingLease> pending_leases_;
    unsigned long long shared_cache_hits_ = 0;
    unsigned long long shared_cache_misses_ = 0;
    unsigned long long shared_cache_evictions_ = 0;

    // Present statistics, same meaning as in Presenter.
    bool have_stats_ = false;
    DXGI_FRAME_STATISTICS last_stats_{};
    unsigned long long refresh_holds_ = 0;
    UINT last_refresh_ = 0;
    UINT64 present_qpc_ = 0;
    double refresh_period_ms_ = 0.0;
    double present_lag_ms_ = 0.0;
    int present_queue_ = 0;
    bool have_sync_ = false;
    UINT last_sync_refresh_ = 0;
    LARGE_INTEGER last_sync_qpc_{};

    brp::diag::PresenterDiag diag_;
};

}  // namespace brp
