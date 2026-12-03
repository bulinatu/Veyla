#pragma once

#include "core/models.h"

namespace brp::next {

// The UI resolves "auto" against the adapter: NVIDIA means the DLSS family,
// everything else means FSR. The engine and the GPU-input predicate must use
// the same resolution instead of comparing the raw model string.
inline bool SrModelResolvesToDlss(const AiSettings& ai, bool nvidia) {
    return ai.sr_model == "dlss" || (ai.sr_model == "auto" && nvidia);
}

// Backend/runtime part of the GPU-input decision. Geometry is checked
// separately because it is only known after the SR output and render target
// have been resolved.
inline bool GpuInputBackendEligible(const AiSettings& ai, bool nvidia,
                                    bool dlss_sr, bool dlss_fg,
                                    int render_target, bool env_disabled) {
    if (env_disabled || render_target >= 2160) {
        return false;
    }
    if (!ai.super_resolution || !ai.frame_generation ||
        ai.fg_backend != AiBackend::DlssFg || ai.neural_render) {
        return false;
    }
    if (!nvidia || !dlss_sr || !dlss_fg) {
        return false;
    }
    return SrModelResolvesToDlss(ai, nvidia);
}

// The zero-copy worker contract requires the decoder texture to be exactly the
// DLSS SR input. A downscaled SR input or a 4K output cannot use it.
inline bool GpuInputGeometryEligible(int sr_in_w, int sr_in_h, int input_w,
                                     int input_h, int out_w, int out_h) {
    if (sr_in_w <= 0 || sr_in_h <= 0 || input_w <= 0 || input_h <= 0 ||
        out_w <= 0 || out_h <= 0) {
        return false;
    }
    if (sr_in_w != input_w || sr_in_h != input_h) {
        return false;
    }
    return static_cast<long long>(out_w) * out_h <= 2560LL * 1440LL;
}

// A worker that takes the shared texture needs no CPU copy. Any other AI
// configuration still needs tightly packed RGBA for its in-process or worker
// CPU path.
inline bool AiNeedsCpuPixels(const AiSettings& ai, bool gpu_input_wanted) {
    if (gpu_input_wanted) {
        return false;
    }
    return ai.super_resolution || ai.neural_render || ai.frame_generation;
}

// The worker reads every field below during Init. fg_multiplier is excluded:
// it is applied live through AiWorkerClient::SetFgMultiplier and must not cause
// a multi-second worker restart.
inline bool AiWorkerRestartRequired(const AiSettings& before,
                                    const AiSettings& after) {
    return before.super_resolution != after.super_resolution ||
           before.sr_output != after.sr_output ||
           before.sr_quality != after.sr_quality ||
           before.sr_preset != after.sr_preset ||
           before.sr_model != after.sr_model ||
           before.frame_generation != after.frame_generation ||
           before.fg_backend != after.fg_backend ||
           before.fsr_quality != after.fsr_quality ||
           before.fsr_sharpness != after.fsr_sharpness ||
           before.neural_render != after.neural_render ||
           before.neural_style != after.neural_style ||
           before.neural_intensity != after.neural_intensity ||
           before.neural_tone != after.neural_tone ||
           before.neural_structure != after.neural_structure ||
           before.neural_skin != after.neural_skin ||
           before.neural_passes != after.neural_passes ||
           before.neural_scale != after.neural_scale ||
           before.neural_ui != after.neural_ui ||
           before.neural_mask != after.neural_mask;
}

// Both the engine and the UI use this condition. A runtime that is present but
// fails validation must never be treated as operational.
inline bool NrRuntimeUsable(bool present, bool valid) {
    return present && valid;
}

}  // namespace brp::next
