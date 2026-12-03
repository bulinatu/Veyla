#pragma once

#include <windows.h>

#include <d3d11.h>

#include <string>

namespace brp::media {

// NVIDIA Reflex low-latency mode for this app's own present chain.
//
// Reflex is not only a game feature: NVAPI exposes the same sleep mode any
// D3D application can use (NvAPI_D3D_SetSleepMode / NvAPI_D3D_Sleep). This is
// the real driver entry point, resolved from nvapi64.dll at runtime; nothing
// here is emulated. It cannot touch the console's input latency.
class NvReflex {
public:
    NvReflex() = default;
    ~NvReflex();

    NvReflex(const NvReflex&) = delete;
    NvReflex& operator=(const NvReflex&) = delete;

    // Loads nvapi64.dll and resolves the three Reflex entry points.
    bool Load(std::string& detail);

    // The device is an IUnknown so the same NVAPI contract works for the
    // D3D11 fallback presenter and the active D3D12 swapchain.
    // 0 off, 1 markers, 2 markers + boost.
    bool SetMode(IUnknown* device, int mode, std::string& detail);
    // Markers/boost only: low_latency_mode stays 0, so the driver's sleep
    // stage is never engaged. This is the mode that does not fight the
    // waitable swapchain clock.
    bool EnableMarkers(IUnknown* device, bool boost, std::string& detail);

    // NVIDIA's marker contract: SIMULATION_START -> SIMULATION_END -> Sleep ->
    // RENDERSUBMIT_START -> RENDERSUBMIT_END -> PRESENT_START -> PRESENT_END.
    // Markers are what let Sleep know where the frame actually is; without them
    // the driver sleeps a fixed budget and fights the swapchain clock.
    void BeginFrame(IUnknown* device);
    void EndSimulation(IUnknown* device);
    void RenderSubmitStart(IUnknown* device);
    void RenderSubmitEnd(IUnknown* device);
    void PresentStart(IUnknown* device);
    void PresentEnd(IUnknown* device);
    bool markers_available() const { return set_latency_marker_ != nullptr; }
    bool markers_enabled() const { return mode_ > 0 && set_latency_marker_ != nullptr; }

    // Call between SIMULATION_END and RENDERSUBMIT_START.
    void Sleep(IUnknown* device);

    bool available() const {
        return set_sleep_mode_ != nullptr && sleep_ != nullptr;
    }
    int mode() const { return mode_; }
    const std::string& status() const { return status_; }

private:
    using QueryInterfaceFn = void*(__cdecl*)(unsigned int);
    using InitializeFn = int(__cdecl*)();
    // NV_SET_SLEEP_MODE_PARAMS_V1: NvU32, then NvBool (NvU8) pairs, then
    // NvU32, then the reserved tail. Layout matters: the driver checks the
    // version word, which is sizeof(struct) | (1 << 16).
    struct SetSleepModeParams {
        unsigned version;
        unsigned char low_latency_mode;
        unsigned char low_latency_boost;
        unsigned minimum_interval_us;
        unsigned char use_markers;
        unsigned char use_min_queue_time;
        unsigned char reserved[30];
    };
    // NV_LATENCY_MARKER_PARAMS: version, frameID at offset 8, marker type at
    // 16, then 64 reserved bytes. Size 88 including tail padding.
    struct LatencyMarkerParams {
        unsigned version;
        unsigned reserved0;
        unsigned long long frame_id;
        unsigned marker_type;
        unsigned char reserved1[64];
    };
    static_assert(sizeof(LatencyMarkerParams) == 88, "NV_LATENCY_MARKER_PARAMS layout");

    using SetSleepModeFn = int(__cdecl*)(IUnknown*, SetSleepModeParams*);
    using SleepFn = int(__cdecl*)(IUnknown*);
    using SetLatencyMarkerFn = int(__cdecl*)(IUnknown*, LatencyMarkerParams*);

    void Mark(IUnknown* device, unsigned marker_type);

    HMODULE module_ = nullptr;
    InitializeFn initialize_ = nullptr;
    SetSleepModeFn set_sleep_mode_ = nullptr;
    SleepFn sleep_ = nullptr;
    SetLatencyMarkerFn set_latency_marker_ = nullptr;
    unsigned long long frame_id_ = 0;
    int mode_ = 0;
    std::string status_;
};

}  // namespace brp::media
