#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <atomic>
#include <deque>
#include <memory>

#include "../diagnostics/frame_telemetry.h"
#include "cpu_frame_pool.h"
#include "frame_content.h"
#include "gpu_frame_lease.h"
#include "gpu_frame_sampler.h"

namespace brp::media {

struct GpuFrameRing;

// A video-processor failure is session-scoped: a new stream must get a fresh
// attempt instead of inheriting the previous session's swscale fallback.
inline void ResetVideoProcessorAttempt(bool& failed, bool& logged) {
    failed = false;
    logged = false;
}

struct DecodedFrame {
    int width = 0;
    int height = 0;
    bool pq = false;             // source transfer is PQ (HDR10)
    // Monotonic identity, unique together with session_id. Carried through
    // NR/SR/FG so a late presentation can be correlated with the exact decoded
    // source frame.
    std::uint64_t session_id = 0;
    std::uint64_t id = 0;
    // steady_clock when the encoded unit entered the decode queue (best
    // available source-arrival proxy), and when the decoder produced the
    // frame. Packet arrival is tracked separately by the encoded queue.
    double source_ms = 0.0;
    double decoded_ms = 0.0;
    // QPC decode/sample evidence. QPC is system-wide; these are for telemetry
    // only and never participate in pacing or dedup decisions.
    // decode_start -> receive_end = decoder output available;
    // receive_end -> decode_end = colour conversion/sample stage;
    // qpc_enqueued = insertion into the decoded queue (queue residence starts
    // here, not at decoder completion).
    std::uint64_t qpc_decode_start = 0;
    std::uint64_t qpc_receive_end = 0;
    std::uint64_t qpc_decode_end = 0;
    std::uint64_t qpc_sample_start = 0;
    std::uint64_t qpc_sample_end = 0;
    std::uint64_t qpc_enqueued = 0;
    // The PS5 callback does not expose the wire frame index.
    std::uint32_t transport_seq = brp::diag::kTransportSeqUnavailable;
    brp::diag::FrameSampleSource sample_source =
        brp::diag::FrameSampleSource::Unavailable;
    brp::diag::DuplicateClass duplicate_class =
        brp::diag::DuplicateClass::Unknown;
    std::int32_t sample_zero = brp::diag::kTelemetryUnavailable;
    std::int32_t sample_changed = brp::diag::kTelemetryUnavailable;
    std::uint8_t telemetry_flags = static_cast<std::uint8_t>(
        brp::diag::kTelemetryTransportSeqUnavailable |
        brp::diag::kTelemetrySampleUnavailable |
        brp::diag::kTelemetryClassifierEvidenceUnavailable);
    // Transport provenance carried from the encoded access unit. A lost or
    // reference-recovered frame must reset SR/FG temporal history.
    int32_t frames_lost = 0;
    bool recovered = false;
    bool discontinuity = false;
    // Explicit source color contract from the decoded AVFrame. -1 means the
    // stream did not specify the field. pq is only true for a complete
    // BT.2020/PQ contract; an incomplete HDR signal is not silently treated as
    // SDR or HDR.
    int color_primaries = -1;
    int color_trc = -1;
    int colorspace = -1;
    int color_range = -1;
    int bit_depth = 8;
    bool hdr_unknown = false;
    std::vector<uint8_t> rgba;  // tightly packed RGBA
    std::uint64_t content_hash = 0;  // legacy; duplicate uses a grey signature
    bool duplicate = false;          // same sampled content as the previous frame
    // Near-identical to the previous frame even when it was not classified as
    // a full repeat (for example the first frame of a slow 60 fps run). The
    // stream may discard these first when a queue backlog needs trimming.
    bool near_duplicate = false;
    // When set, the picture already exists as an RGBA texture on the shared
    // device and rgba is empty. gpu_lease keeps the ring, SRV, NT handle and
    // shared fence alive while this frame is queued or presented.
    void* gpu_view = nullptr;   // ID3D11ShaderResourceView*
    // NT shared handle for the same texture, for a DX12 presenter.
    void* gpu_shared = nullptr;
    // Producer fence handle/value. The DX12 consumer must wait for this value
    // before sampling the shared texture.
    void* gpu_fence = nullptr;  // HANDLE, owned by the leased ring
    std::uint64_t gpu_fence_value = 0;
    std::shared_ptr<GpuFrameLease> gpu_lease;
    // The RGBA vector is borrowed from this pool while this frame owns it. The
    // vector is returned only when the frame is destroyed or replaced.
    std::shared_ptr<CpuFramePool> cpu_pool;

    DecodedFrame() = default;
    DecodedFrame(const DecodedFrame&) = delete;
    DecodedFrame& operator=(const DecodedFrame&) = delete;
    DecodedFrame(DecodedFrame&&) noexcept = default;
    DecodedFrame& operator=(DecodedFrame&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        ReleaseCpuBuffer();
        width = other.width;
        height = other.height;
        pq = other.pq;
        session_id = other.session_id;
        id = other.id;
        source_ms = other.source_ms;
        decoded_ms = other.decoded_ms;
        qpc_decode_start = other.qpc_decode_start;
        qpc_receive_end = other.qpc_receive_end;
        qpc_decode_end = other.qpc_decode_end;
        qpc_sample_start = other.qpc_sample_start;
        qpc_sample_end = other.qpc_sample_end;
        qpc_enqueued = other.qpc_enqueued;
        transport_seq = other.transport_seq;
        sample_source = other.sample_source;
        duplicate_class = other.duplicate_class;
        sample_zero = other.sample_zero;
        sample_changed = other.sample_changed;
        telemetry_flags = other.telemetry_flags;
        frames_lost = other.frames_lost;
        recovered = other.recovered;
        discontinuity = other.discontinuity;
        color_primaries = other.color_primaries;
        color_trc = other.color_trc;
        colorspace = other.colorspace;
        color_range = other.color_range;
        bit_depth = other.bit_depth;
        hdr_unknown = other.hdr_unknown;
        rgba = std::move(other.rgba);
        content_hash = other.content_hash;
        duplicate = other.duplicate;
        near_duplicate = other.near_duplicate;
        gpu_view = other.gpu_view;
        gpu_shared = other.gpu_shared;
        gpu_fence = other.gpu_fence;
        gpu_fence_value = other.gpu_fence_value;
        gpu_lease = std::move(other.gpu_lease);
        cpu_pool = std::move(other.cpu_pool);
        return *this;
    }
    ~DecodedFrame() { ReleaseCpuBuffer(); }

    void ReleaseCpuBuffer() {
        if (cpu_pool && !rgba.empty()) {
            cpu_pool->Give(std::move(rgba));
        }
    }
};

enum class StreamCodec { H264, Hevc };

// Selectable decode backend. Auto prefers D3D11VA, then D3D12VA/Vulkan; an
// explicit backend falls back to software (with a note) if the driver or the
// FFmpeg build cannot provide it.
enum class DecodeBackend : int {
    Auto = 0,
    D3D11VA = 1,
    D3D12VA = 2,
    Vulkan = 3,
    DXVA2 = 4,
    CUDA = 5,
    Software = 6,
};

// Minimal libavcodec decoder with two modes:
//   * file/container mode (Open + Next) for validation and tooling,
//   * live mode (OpenStream + Feed + Receive) for Remote Play access units.
class Decoder {
public:
    Decoder() = default;
    ~Decoder();

    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;

    // --- file mode ---
    bool Open(const std::string& path, std::string& error);
    bool Next(DecodedFrame& frame, std::string& error);

    // --- live mode ---
    bool OpenStream(StreamCodec codec, std::string& error);
    // Feeds one access unit (Annex-B). Returns true if accepted.
    bool Feed(const uint8_t* data, size_t size);
    // Drains decoded frames. Returns false when no frame is ready.
    bool Receive(DecodedFrame& frame);

    void Close();

    void SetBackend(DecodeBackend backend) { requested_backend_ = backend; }
    // Decode on an existing D3D11 device (the presenter's). When set, the
    // video-processor output can be presented directly, without a CPU copy.
    void SetExternalDevice(void* device, void* context) {
        if (device != external_device_) {
            ReleaseGpuLumaDevice();
        }
        external_device_ = device;
        external_context_ = context;
    }
    // True: always produce CPU RGBA (AI features need it). False: keep the
    // picture on the GPU and expose DecodedFrame::gpu_view, unless no shared
    // device was supplied.
    void SetCpuPixels(bool cpu) { cpu_pixels_.store(cpu || external_device_ == nullptr); }
    bool shared_device() const { return external_device_ != nullptr; }
    DecodeBackend requested_backend() const { return requested_backend_; }
    DecodeBackend active_backend() const { return active_backend_; }
    std::string backend_name() const { return backend_name_; }
    std::string backend_note() const { return backend_note_; }

    // 0 bilinear, 1 bicubic, 2 lanczos. Applies to the YUV->RGB/chroma stage.
    void SetChromaQuality(int quality) { chroma_quality_ = quality; }
    int chroma_quality() const { return chroma_quality_; }

    std::string codec_name() const { return codec_name_; }
    int width() const { return width_; }
    int height() const { return height_; }
    int frame_count() const { return frame_count_; }
    bool hardware() const { return hardware_; }

    // Requests a keyframe path; Remote Play resends an IDR when the decoder
    // rejects a sample.
    bool need_keyframe() const { return need_keyframe_; }
    void clear_keyframe_request() { need_keyframe_ = false; }

    // CPU RGBA pool counters. Exposed for diagnostics and deterministic tests;
    // not written to disk per frame.
    CpuFramePoolStats cpu_pool_stats() const {
        return cpu_pool_ ? cpu_pool_->Stats() : CpuFramePoolStats{};
    }

private:
    bool InitCodec(const void* codec, const void* params, std::string& error);
    bool Drain(DecodedFrame& frame);
    // Correct EAGAIN receive-and-retry: drain one ready output frame into the
    // pending queue, then let Feed retry the unsent packet. Bounded to one
    // frame because the live loop calls Receive immediately after Feed.
    bool DrainPendingFrame();
    bool Convert(const void* frame, DecodedFrame& out);
    // Content-sample provenance: CPU RGBA, GPU RGBA and GPU luma signatures are
    // never compared with each other. A switch resets the classifier.
    enum SampleSource {
        kSampleNone = 0,
        kSampleCpu = 1,
        kSampleGpuRgba = 2,
        kSampleGpuLuma = 3,
    };
    bool ClassifySample(const std::vector<std::uint8_t>& sample,
                        bool& near_duplicate, DecodedFrame* out = nullptr);
    bool ClassifySampleFrom(const std::vector<std::uint8_t>& sample, int source,
                            bool& near_duplicate,
                            DecodedFrame* out = nullptr);
    bool SampleGpuLuma(void* device, void* texture, int slice, int width,
                       int height, std::vector<std::uint8_t>& out);
    void ReleaseGpuLumaDevice();
    void ReleaseVideoProcessor();
    bool ConvertWithVideoProcessor(const void* frame_ptr, DecodedFrame& out);
    void EnsureCpuFrame(DecodedFrame& out, std::size_t bytes);

    void* format_ = nullptr;       // AVFormatContext*
    void* codec_ = nullptr;        // AVCodecContext*
    void* packet_ = nullptr;       // AVPacket*
    void* frame_ = nullptr;        // AVFrame*
    void* scaler_ = nullptr;       // SwsContext*
    void* hw_device_ = nullptr;    // AVBufferRef* (D3D11VA)
    void* sw_frame_ = nullptr;     // AVFrame* for hw->system transfer
    void* parser_ = nullptr;       // AVCodecParserContext*
    // A frame drained to satisfy avcodec_send_packet's EAGAIN contract. It is
    // returned by Receive() before the decoder is drained again, preserving
    // frame order without silently discarding the rejected access unit.
    std::deque<DecodedFrame> pending_frames_;
    // D3D11 video-processor colour conversion (borrowed device, owned objects).
    void* vp_device_ = nullptr;    // ID3D11VideoDevice* (owned by the hw device)
    void* vp_context_ = nullptr;   // ID3D11VideoContext* (owned by the hw device)
    void* vp_immediate_ = nullptr; // ID3D11DeviceContext* (owned by the hw device)
    void* vp_enum_ = nullptr;      // ID3D11VideoProcessorEnumerator*
    void* vp_processor_ = nullptr; // ID3D11VideoProcessor*
    void* vp_out_ = nullptr;       // ID3D11Texture2D* (RGBA render target)
    void* vp_out_view_ = nullptr;  // cached output view for vp_out_
    void* vp_stage_ = nullptr;     // ID3D11Texture2D* (RGBA staging)
    // GPU-only RGBA ring. The ring owns the textures, SRVs, NT handles and the
    // producer fence; each decoded frame holds a lease that keeps it alive.
    std::shared_ptr<GpuFrameRing> gpu_ring_;
    // Retired rings stay alive for the session so a frame that is still in the
    // delivery path can never reference a closed shared handle. Bounded to a
    // few rings; a ring is only a pair of 1080p/4K RGBA textures.
    std::vector<std::shared_ptr<GpuFrameRing>> retired_gpu_rings_;
    bool gpu_ring_failed_ = false;
    bool gpu_lease_pressure_logged_ = false;
    // Session-scoped CPU frame storage. DecodedFrame holds a shared reference
    // while it owns a vector, so disconnect can shut the pool down without
    // waiting for outstanding consumers.
    std::shared_ptr<CpuFramePool> cpu_pool_;
    void* external_device_ = nullptr;   // borrowed ID3D11Device*
    void* external_context_ = nullptr;  // borrowed ID3D11DeviceContext*
    std::atomic<bool> cpu_pixels_{true};
    // Shared CPU/GPU classifier. The 64x64 grey signature is the only content
    // identity available in this transport; the classifier also checks the
    // source cadence so a static 60 fps scene is not mistaken for 30 fps
    // repeats.
    FrameContentClassifier content_classifier_;
    int sample_source_ = kSampleNone;
    std::vector<std::uint8_t> sample_scratch_;
    // GPU-side 64x64 grey sampler. It reads only 4 KB back to the CPU and is
    // created lazily; failure keeps duplicate=false (safe, no false drops).
    GpuFrameSampler gpu_sampler_;
    // Lazily queried ID3D11Device3 for the NV12 Y-plane SRV. It is released
    // when the video processor is released, so a new session re-queries it.
    void* gpu_luma_device3_ = nullptr;
    bool luma_sample_logged_ = false;
    bool luma_fallback_logged_ = false;
    int vp_in_w_ = 0;
    int vp_in_h_ = 0;
    int vp_out_w_ = 0;
    int vp_out_h_ = 0;
    int vp_in_format_ = 0;
    bool vp_failed_ = false;
    bool vp_enabled_ = true;
    bool vp_logged_ = false;
    bool streaming_ = false;
    bool hardware_ = false;
    bool need_keyframe_ = false;
    int stream_index_ = -1;
    int width_ = 0;
    int height_ = 0;
    int frame_count_ = 0;
    DecodeBackend requested_backend_ = DecodeBackend::Auto;
    DecodeBackend active_backend_ = DecodeBackend::Software;
    std::string backend_name_ = "software";
    std::string backend_note_;
    int chroma_quality_ = 1;
    std::string codec_name_;
};

}  // namespace brp::media
