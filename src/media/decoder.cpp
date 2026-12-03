#include "media/decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <libavutil/hwcontext_d3d11va.h>

namespace brp::media {
namespace {

AVFormatContext* Fmt(void* p) { return static_cast<AVFormatContext*>(p); }
AVCodecContext* Ctx(void* p) { return static_cast<AVCodecContext*>(p); }
AVPacket* Pkt(void* p) { return static_cast<AVPacket*>(p); }
AVFrame* Frm(void* p) { return static_cast<AVFrame*>(p); }
SwsContext* Sws(void* p) { return static_cast<SwsContext*>(p); }
AVCodecParserContext* Parser(void* p) { return static_cast<AVCodecParserContext*>(p); }

namespace {

// Optional per-stage decode timing (BRP_DECODE_PROBE=1). The live path is
// single-threaded, so plain counters are enough; the probe is compiled in but
// costs one steady_clock read per stage only when the variable is set.
struct DecodeProbe {
    bool enabled = std::getenv("BRP_DECODE_PROBE") != nullptr;
    int frames = 0;
    double receive = 0.0;
    double transfer = 0.0;
    double resize = 0.0;
    double scale = 0.0;
    double vp = 0.0;
    double sample = 0.0;

    static double Ms(std::chrono::steady_clock::time_point from,
                     std::chrono::steady_clock::time_point to) {
        return std::chrono::duration<double, std::milli>(to - from).count();
    }

    void Report() {
        if (!enabled) {
            return;
        }
        if (++frames < 60) {
            return;
        }
        const double n = static_cast<double>(frames);
        std::fprintf(stderr,
                     "[decode-probe] recv %.2f transfer %.2f resize %.2f scale %.2f vp %.2f sample %.3f ms\n",
                     receive / n, transfer / n, resize / n, scale / n, vp / n,
                     sample / n);
        frames = 0;
        receive = transfer = resize = scale = vp = sample = 0.0;
    }
};

DecodeProbe g_decode_probe;

// Diagnostic A/B switch for the GPU content sampler. Dedup is on by default;
// BRP_GPU_DEDUP=0 reproduces the pre-Step-03 behavior (all GPU frames unique).
bool GpuDedupEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("BRP_GPU_DEDUP");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

}  // namespace
}  // namespace

// Two shared textures plus a lease per decoded frame. A slot is never written
// while any queue/presenter copy of its lease exists. The shared D3D11 fence is
// signalled after VideoProcessorBlt so the DX12 consumer can queue a wait
// without a CPU sleep; the ring itself stays alive through the lease owner.
class GpuFrameRing : public std::enable_shared_from_this<GpuFrameRing> {
public:
    static constexpr int kSlots = 3;

    static std::shared_ptr<GpuFrameRing> Create(ID3D11Device* device,
                                                ID3D11DeviceContext* context,
                                                int width, int height) {
        if (!device || !context || width <= 0 || height <= 0) {
            return {};
        }
        std::shared_ptr<GpuFrameRing> ring(new GpuFrameRing(width, height));
        if (!ring->Init(device, context)) {
            return {};
        }
        return ring;
    }

    ~GpuFrameRing() {
        for (HANDLE& handle : texture_handles_) {
            if (handle) {
                ::CloseHandle(handle);
                handle = nullptr;
            }
        }
        if (fence_handle_) {
            ::CloseHandle(fence_handle_);
            fence_handle_ = nullptr;
        }
    }

    std::shared_ptr<GpuFrameLease> TryAcquire() {
        return pool_.TryAcquire(shared_from_this());
    }

    ID3D11Texture2D* texture(int slot) const {
        return slot >= 0 && slot < kSlots ? textures_[slot].Get() : nullptr;
    }
    ID3D11ShaderResourceView* srv(int slot) const {
        return slot >= 0 && slot < kSlots ? srvs_[slot].Get() : nullptr;
    }
    HANDLE shared_handle(int slot) const {
        return slot >= 0 && slot < kSlots ? texture_handles_[slot] : nullptr;
    }
    HANDLE fence_handle() const { return fence_handle_; }
    int width() const { return width_; }
    int height() const { return height_; }

    // Queues the fence signal after the caller's video-processor blit. The
    // caller must call this immediately after the successful blit on the same
    // immediate context. Returns 0 on failure (the caller must fall back).
    std::uint64_t Signal() {
        if (!fence_ || !context4_ || !context_) {
            return 0;
        }
        const std::uint64_t value = ++fence_value_;
        if (FAILED(context4_->Signal(fence_.Get(), value))) {
            return 0;
        }
        context_->Flush();
        return value;
    }

private:
    GpuFrameRing(int width, int height)
        : pool_(kSlots), width_(width), height_(height) {}

    bool Init(ID3D11Device* device, ID3D11DeviceContext* context) {
        Microsoft::WRL::ComPtr<ID3D11Device5> device5;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device5))) ||
            FAILED(context->QueryInterface(IID_PPV_ARGS(&context4_)))) {
            return false;
        }
        context_ = context;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(width_);
        desc.Height = static_cast<UINT>(height_);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags =
            D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        for (int i = 0; i < kSlots; ++i) {
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &textures_[i])) ||
                FAILED(device->CreateShaderResourceView(textures_[i].Get(), nullptr,
                                                        &srvs_[i]))) {
                return false;
            }
            Microsoft::WRL::ComPtr<IDXGIResource1> dxgi;
            if (FAILED(textures_[i].As(&dxgi)) ||
                FAILED(dxgi->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                                &texture_handles_[i]))) {
                return false;
            }
        }
        if (FAILED(device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED,
                                        IID_PPV_ARGS(&fence_))) ||
            FAILED(fence_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                              &fence_handle_))) {
            return false;
        }
        return true;
    }

    GpuFrameLeasePool pool_;
    int width_ = 0;
    int height_ = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> textures_[kSlots];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srvs_[kSlots];
    HANDLE texture_handles_[kSlots] = {};
    Microsoft::WRL::ComPtr<ID3D11Fence> fence_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context4_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    HANDLE fence_handle_ = nullptr;
    std::uint64_t fence_value_ = 0;
};

Decoder::~Decoder() {
    Close();
}

bool Decoder::ClassifySampleFrom(const std::vector<std::uint8_t>& sample,
                                 int source, bool& near_duplicate,
                                 DecodedFrame* out) {
    if (source != sample_source_) {
        content_classifier_.Reset();
        sample_source_ = source;
    }
    const bool duplicate = content_classifier_.Classify(
        sample, MonotonicMs(), near_duplicate, source == kSampleGpuLuma);
    if (out) {
        const bool sample_valid = sample.size() == kSampleCount;
        out->sample_source =
            sample_valid
                ? brp::diag::SampleSourceForClassifier(source)
                : brp::diag::FrameSampleSource::Unavailable;
        out->sample_zero = content_classifier_.LastZero();
        out->sample_changed = content_classifier_.LastChanged();
        out->duplicate_class =
            brp::diag::DuplicateClassFor(duplicate, near_duplicate);
        if (sample_valid) {
            out->telemetry_flags &= static_cast<std::uint8_t>(
                ~brp::diag::kTelemetrySampleUnavailable);
        }
        if (sample_valid &&
            brp::diag::ClassifierEvidenceAvailable(out->sample_zero,
                                                   out->sample_changed)) {
            out->telemetry_flags &= static_cast<std::uint8_t>(
                ~brp::diag::kTelemetryClassifierEvidenceUnavailable);
        }
    }
    return duplicate;
}

bool Decoder::ClassifySample(const std::vector<std::uint8_t>& sample,
                             bool& near_duplicate, DecodedFrame* out) {
    return ClassifySampleFrom(sample, kSampleCpu, near_duplicate, out);
}

void Decoder::ReleaseGpuLumaDevice() {
    if (gpu_luma_device3_) {
        static_cast<ID3D11Device3*>(gpu_luma_device3_)->Release();
        gpu_luma_device3_ = nullptr;
    }
}

bool Decoder::SampleGpuLuma(void* device_ptr, void* texture_ptr, int slice,
                            int width, int height,
                            std::vector<std::uint8_t>& out) {
    auto* device = static_cast<ID3D11Device*>(device_ptr);
    auto* texture = static_cast<ID3D11Texture2D*>(texture_ptr);
    auto* context = static_cast<ID3D11DeviceContext*>(vp_immediate_);
    if (!device || !texture || !context || slice < 0) {
        return false;
    }
    if (!gpu_luma_device3_) {
        ID3D11Device3* device3 = nullptr;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device3))) || !device3) {
            return false;
        }
        gpu_luma_device3_ = device3;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC1 sd{};
    sd.Format = DXGI_FORMAT_R8_UNORM;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray.MostDetailedMip = 0;
    sd.Texture2DArray.MipLevels = 1;
    sd.Texture2DArray.FirstArraySlice = static_cast<UINT>(slice);
    sd.Texture2DArray.ArraySize = 1;
    sd.Texture2DArray.PlaneSlice = 0;
    ID3D11ShaderResourceView1* srv = nullptr;
    const HRESULT hr = static_cast<ID3D11Device3*>(gpu_luma_device3_)
                           ->CreateShaderResourceView1(texture, &sd, &srv);
    if (FAILED(hr) || !srv) {
        return false;
    }
    const bool ok = gpu_sampler_.Sample(device, context, srv, width, height, out,
                                        true);
    srv->Release();
    return ok;
}

void Decoder::Close() {
    ReleaseVideoProcessor();
    gpu_sampler_.Release();
    content_classifier_.Reset();
    retired_gpu_rings_.clear();
    if (parser_) {
        av_parser_close(Parser(parser_));
        parser_ = nullptr;
    }
    if (scaler_) {
        sws_freeContext(Sws(scaler_));
        scaler_ = nullptr;
    }
    if (sw_frame_) {
        av_frame_free(reinterpret_cast<AVFrame**>(&sw_frame_));
    }
    if (frame_) {
        av_frame_free(reinterpret_cast<AVFrame**>(&frame_));
    }
    if (packet_) {
        av_packet_free(reinterpret_cast<AVPacket**>(&packet_));
    }
    if (codec_) {
        avcodec_free_context(reinterpret_cast<AVCodecContext**>(&codec_));
    }
    if (hw_device_) {
        av_buffer_unref(reinterpret_cast<AVBufferRef**>(&hw_device_));
    }
    if (format_) {
        avformat_close_input(reinterpret_cast<AVFormatContext**>(&format_));
    }
    streaming_ = false;
    hardware_ = false;
    need_keyframe_ = false;
    stream_index_ = -1;
    // A new stream gets a fresh chance at the hardware video processor. This
    // latch is session-scoped; leaving it set after Close() made every later
    // reconnect stay on swscale after one transient VP failure.
    ResetVideoProcessorAttempt(vp_failed_, vp_logged_);
    content_classifier_.Reset();
    pending_frames_.clear();
    // Outstanding DecodedFrames keep the pool state alive through their
    // shared_ptr, but Give() sees the shutdown and frees instead of retaining
    // storage after disconnect.
    if (cpu_pool_) {
        cpu_pool_->Shutdown();
        cpu_pool_.reset();
    }
}

bool Decoder::InitCodec(const void* codec_ptr, const void* params_ptr, std::string& error) {
    const AVCodec* decoder = static_cast<const AVCodec*>(codec_ptr);

    auto apply_params = [&](AVCodecContext* context) {
        if (!params_ptr) {
            return true;
        }
        return avcodec_parameters_to_context(
                   context, static_cast<const AVCodecParameters*>(params_ptr)) >= 0;
    };

    codec_ = avcodec_alloc_context3(decoder);
    if (!codec_) {
        error = "cannot create decoder context";
        return false;
    }
    if (!apply_params(Ctx(codec_))) {
        error = "cannot apply stream parameters";
        return false;
    }

    auto backend_name = [](AVHWDeviceType type) -> const char* {
        switch (type) {
            case AV_HWDEVICE_TYPE_D3D11VA: return "d3d11va";
            case AV_HWDEVICE_TYPE_D3D12VA: return "d3d12va";
            case AV_HWDEVICE_TYPE_VULKAN: return "vulkan";
            case AV_HWDEVICE_TYPE_DXVA2: return "dxva2";
            case AV_HWDEVICE_TYPE_CUDA: return "cuda";
            default: return "software";
        }
    };
    auto backend_kind = [](AVHWDeviceType type) -> DecodeBackend {
        switch (type) {
            case AV_HWDEVICE_TYPE_D3D11VA: return DecodeBackend::D3D11VA;
            case AV_HWDEVICE_TYPE_D3D12VA: return DecodeBackend::D3D12VA;
            case AV_HWDEVICE_TYPE_VULKAN: return DecodeBackend::Vulkan;
            case AV_HWDEVICE_TYPE_DXVA2: return DecodeBackend::DXVA2;
            case AV_HWDEVICE_TYPE_CUDA: return DecodeBackend::CUDA;
            default: return DecodeBackend::Software;
        }
    };
    auto codec_supports = [&](AVHWDeviceType type) {
        for (int i = 0;; ++i) {
            const AVCodecHWConfig* config = avcodec_get_hw_config(decoder, i);
            if (!config) {
                return false;
            }
            if ((config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
                config->device_type == type) {
                return true;
            }
        }
    };

    std::vector<AVHWDeviceType> order;
    switch (requested_backend_) {
        case DecodeBackend::Auto:
            order = {AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_D3D12VA,
                     AV_HWDEVICE_TYPE_CUDA, AV_HWDEVICE_TYPE_VULKAN,
                     AV_HWDEVICE_TYPE_DXVA2};
            break;
        case DecodeBackend::D3D11VA:
            order = {AV_HWDEVICE_TYPE_D3D11VA};
            break;
        case DecodeBackend::D3D12VA:
            order = {AV_HWDEVICE_TYPE_D3D12VA};
            break;
        case DecodeBackend::Vulkan:
            order = {AV_HWDEVICE_TYPE_VULKAN};
            break;
        case DecodeBackend::DXVA2:
            order = {AV_HWDEVICE_TYPE_DXVA2};
            break;
        case DecodeBackend::CUDA:
            order = {AV_HWDEVICE_TYPE_CUDA};
            break;
        case DecodeBackend::Software:
            break;
    }

    backend_note_.clear();
    AVBufferRef* hw = nullptr;
    AVHWDeviceType chosen = AV_HWDEVICE_TYPE_NONE;
    auto create_device = [&](AVHWDeviceType type, AVBufferRef** out) -> int {
        if (type == AV_HWDEVICE_TYPE_D3D11VA && external_device_) {
            AVBufferRef* ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
            if (!ref) {
                return AVERROR(ENOMEM);
            }
            auto* device_ctx = reinterpret_cast<AVHWDeviceContext*>(ref->data);
            auto* d3d = static_cast<AVD3D11VADeviceContext*>(device_ctx->hwctx);
            d3d->device = static_cast<ID3D11Device*>(external_device_);
            d3d->device->AddRef();
            if (external_context_) {
                d3d->device_context = static_cast<ID3D11DeviceContext*>(external_context_);
                d3d->device_context->AddRef();
            }
            const int err = av_hwdevice_ctx_init(ref);
            if (err < 0) {
                av_buffer_unref(&ref);
                return err;
            }
            *out = ref;
            return 0;
        }
        return av_hwdevice_ctx_create(out, type, nullptr, nullptr, 0);
    };
    for (AVHWDeviceType type : order) {
        if (!codec_supports(type)) {
            backend_note_ += std::string(backend_name(type)) + " not offered by codec; ";
            continue;
        }
        if (create_device(type, &hw) < 0) {
            backend_note_ += std::string(backend_name(type)) + " device creation failed; ";
            hw = nullptr;
            continue;
        }
        Ctx(codec_)->hw_device_ctx = av_buffer_ref(hw);
        chosen = type;
        break;
    }
    if (chosen != AV_HWDEVICE_TYPE_NONE) {
        hw_device_ = hw;
    } else if (requested_backend_ != DecodeBackend::Software) {
        backend_note_ += "falling back to software";
    }

    int open_result = avcodec_open2(Ctx(codec_), decoder, nullptr);
    bool using_hw = chosen != AV_HWDEVICE_TYPE_NONE;
    if (open_result < 0 && using_hw) {
        // The device exists but this codec/FFmpeg build cannot drive it: retry
        // with a clean software context instead of failing the whole session.
        if (hw_device_) {
            av_buffer_unref(reinterpret_cast<AVBufferRef**>(&hw_device_));
        }
        avcodec_free_context(reinterpret_cast<AVCodecContext**>(&codec_));
        codec_ = avcodec_alloc_context3(decoder);
        if (!codec_ || !apply_params(Ctx(codec_))) {
            error = "cannot create software fallback context";
            return false;
        }
        open_result = avcodec_open2(Ctx(codec_), decoder, nullptr);
        using_hw = false;
        chosen = AV_HWDEVICE_TYPE_NONE;
        backend_note_ += "hardware open failed; software";
    }
    if (open_result < 0) {
        error = "cannot open decoder";
        return false;
    }

    hardware_ = using_hw;
    active_backend_ = using_hw ? backend_kind(chosen) : DecodeBackend::Software;
    backend_name_ = backend_name(chosen);
    std::fprintf(stderr, "[decode] backend=%s requested=%d%s%s\n", backend_name_.c_str(),
                 static_cast<int>(requested_backend_),
                 backend_note_.empty() ? "" : " note=", backend_note_.c_str());
    // Reorder delay: if this is zero the decoder already emits in display
    // order and AV_CODEC_FLAG_LOW_DELAY has nothing to save.
    std::fprintf(stderr, "[decode] reorder has_b_frames=%d\n", Ctx(codec_)->has_b_frames);

    codec_name_ = decoder->name;
    width_ = Ctx(codec_)->width;
    height_ = Ctx(codec_)->height;

    if (!packet_) {
        packet_ = av_packet_alloc();
    }
    if (!frame_) {
        frame_ = av_frame_alloc();
    }
    if (!packet_ || !frame_) {
        error = "cannot allocate frame/packet";
        return false;
    }
    return true;
}

bool Decoder::Open(const std::string& path, std::string& error) {
    Close();
    cpu_pool_ = std::make_shared<CpuFramePool>();

    if (avformat_open_input(reinterpret_cast<AVFormatContext**>(&format_), path.c_str(), nullptr,
                            nullptr) < 0) {
        error = "cannot open input";
        return false;
    }
    if (avformat_find_stream_info(Fmt(format_), nullptr) < 0) {
        error = "cannot read stream info";
        Close();
        return false;
    }

    stream_index_ = av_find_best_stream(Fmt(format_), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (stream_index_ < 0) {
        error = "no video stream";
        Close();
        return false;
    }

    AVCodecParameters* params = Fmt(format_)->streams[stream_index_]->codecpar;
    const AVCodec* decoder = avcodec_find_decoder(params->codec_id);
    if (!decoder) {
        error = "no decoder for this codec";
        Close();
        return false;
    }
    if (!InitCodec(decoder, params, error)) {
        Close();
        return false;
    }
    if (avcodec_parameters_to_context(Ctx(codec_), params) < 0) {
        error = "cannot apply stream parameters";
        Close();
        return false;
    }
    return true;
}

bool Decoder::OpenStream(StreamCodec codec, std::string& error) {
    Close();
    cpu_pool_ = std::make_shared<CpuFramePool>();
    streaming_ = true;

    const AVCodecID id = codec == StreamCodec::Hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    const AVCodec* decoder = avcodec_find_decoder(id);
    if (!decoder) {
        error = "decoder not available";
        return false;
    }
    if (!InitCodec(decoder, nullptr, error)) {
        Close();
        return false;
    }

    parser_ = av_parser_init(id);
    if (!parser_) {
        error = "cannot create parser";
        Close();
        return false;
    }
    return true;
}

bool Decoder::Feed(const uint8_t* data, size_t size) {
    if (!streaming_ || !parser_ || !codec_ || !packet_ || !data || size == 0) {
        return false;
    }

    size_t offset = 0;
    bool accepted = true;

    while (offset < size) {
        uint8_t* parsed = nullptr;
        int parsed_size = 0;
        const int consumed = av_parser_parse2(Parser(parser_), Ctx(codec_), &parsed, &parsed_size,
                                              data + offset, static_cast<int>(size - offset),
                                              AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
        if (consumed < 0) {
            need_keyframe_ = true;
            return false;
        }
        offset += static_cast<size_t>(consumed);

        if (parsed_size > 0) {
            // The live path has one decoder thread and one packet in flight.
            // Reusing the member packet removes an AVPacket alloc/free pair
            // from every access unit; the payload allocation remains because
            // FFmpeg may keep it referenced until the frame is received.
            AVPacket* packet = Pkt(packet_);
            av_packet_unref(packet);
            if (av_new_packet(packet, parsed_size) < 0) {
                return false;
            }
            std::memcpy(packet->data, parsed, parsed_size);
            packet->pts = AV_NOPTS_VALUE;
            packet->dts = AV_NOPTS_VALUE;

            const int sent_first = avcodec_send_packet(Ctx(codec_), packet);
            int sent = sent_first;
            if (sent == AVERROR(EAGAIN) && pending_frames_.empty() &&
                DrainPendingFrame()) {
                // FFmpeg requires the caller to receive output before retrying
                // a packet that returned EAGAIN. The drained frame is queued and
                // returned by Receive() first, so no picture is lost.
                sent = avcodec_send_packet(Ctx(codec_), packet);
            }
            av_packet_unref(packet);

            if (sent == AVERROR(EAGAIN)) {
                // Still refused after a successful receive: the input queue is
                // genuinely stuck. Do not pretend it was accepted; the caller
                // will request an IDR and resynchronise.
                need_keyframe_ = true;
                accepted = false;
            } else if (sent < 0) {
                need_keyframe_ = true;
                accepted = false;
            }
        }

        if (consumed == 0 && parsed_size == 0) {
            break;
        }
    }
    return accepted;
}

bool Decoder::Receive(DecodedFrame& frame) {
    if (!pending_frames_.empty()) {
        frame = std::move(pending_frames_.front());
        pending_frames_.pop_front();
        return true;
    }
    if (!codec_) {
        return false;
    }
    return Drain(frame);
}

bool Decoder::DrainPendingFrame() {
    if (!codec_) {
        return false;
    }
    DecodedFrame frame;
    if (!Drain(frame)) {
        return false;
    }
    pending_frames_.push_back(std::move(frame));
    return true;
}

bool Decoder::Drain(DecodedFrame& out) {
    while (true) {
        const auto receive_started = std::chrono::steady_clock::now();
        const int received = avcodec_receive_frame(Ctx(codec_), Frm(frame_));
        if (g_decode_probe.enabled) {
            g_decode_probe.receive +=
                DecodeProbe::Ms(receive_started, std::chrono::steady_clock::now());
        }
        if (received == 0) {
            out.qpc_receive_end = brp::diag::QpcNow();
            const bool ok = Convert(Frm(frame_), out);
            if (ok) {
                out.qpc_decode_end = brp::diag::QpcNow();
            }
            static const bool decode_meta =
                std::getenv("VEYLA_DECODE_META") != nullptr;
            if (decode_meta) {
                const AVFrame* meta = Frm(frame_);
                std::fprintf(
                    stderr,
                    "[decode-meta] n=%d pts=%lld pkt_dts=%lld repeat=%d flags=0x%x "
                    "duration=%lld buf0=%d dup=%d near=%d\n",
                    frame_count_, static_cast<long long>(meta->pts),
                    static_cast<long long>(meta->pkt_dts), meta->repeat_pict,
                    meta->flags, static_cast<long long>(meta->duration),
                    meta->buf[0] ? static_cast<int>(meta->buf[0]->size) : 0,
                    out.duplicate ? 1 : 0, out.near_duplicate ? 1 : 0);
            }
            g_decode_probe.Report();
            av_frame_unref(Frm(frame_));
            return ok;
        }
        if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) {
            return false;
        }
        need_keyframe_ = true;
        return false;
    }
}

void Decoder::ReleaseVideoProcessor() {
    content_classifier_.Reset();
    sample_source_ = kSampleNone;
    ReleaseGpuLumaDevice();
    luma_sample_logged_ = false;
    luma_fallback_logged_ = false;
    // Outstanding frame leases keep the ring (and its shared handles/fence)
    // alive; this only drops the decoder's own reference.
    if (gpu_ring_) {
        retired_gpu_rings_.push_back(std::move(gpu_ring_));
        // Keep a bounded history. A frame in the delivery path also holds a
        // lease owner, so this is a safety net, not the primary lifetime rule.
        constexpr std::size_t kMaxRetiredRings = 3;
        if (retired_gpu_rings_.size() > kMaxRetiredRings) {
            retired_gpu_rings_.erase(retired_gpu_rings_.begin());
        }
    }
    gpu_ring_.reset();
    gpu_ring_failed_ = false;
    gpu_lease_pressure_logged_ = false;
    if (vp_stage_) {
        static_cast<ID3D11Texture2D*>(vp_stage_)->Release();
        vp_stage_ = nullptr;
    }
    if (vp_out_view_) {
        static_cast<ID3D11VideoProcessorOutputView*>(vp_out_view_)->Release();
        vp_out_view_ = nullptr;
    }
    if (vp_out_) {
        static_cast<ID3D11Texture2D*>(vp_out_)->Release();
        vp_out_ = nullptr;
    }
    if (vp_processor_) {
        static_cast<ID3D11VideoProcessor*>(vp_processor_)->Release();
        vp_processor_ = nullptr;
    }
    if (vp_enum_) {
        static_cast<ID3D11VideoProcessorEnumerator*>(vp_enum_)->Release();
        vp_enum_ = nullptr;
    }
    vp_device_ = nullptr;
    vp_context_ = nullptr;
    vp_immediate_ = nullptr;
    vp_in_w_ = 0;
    vp_in_h_ = 0;
    vp_out_w_ = 0;
    vp_out_h_ = 0;
    vp_in_format_ = 0;
}

void Decoder::EnsureCpuFrame(DecodedFrame& out, std::size_t bytes) {
    if (bytes == 0) {
        return;
    }
    // Diagnostic A/B switch: BRP_CPU_FRAME_POOL=0 reproduces the old fresh-vector
    // path without changing production defaults.
    static const bool pool_disabled = [] {
        const char* value = std::getenv("BRP_CPU_FRAME_POOL");
        return value != nullptr && std::atoi(value) == 0;
    }();
    if (pool_disabled || !cpu_pool_) {
        out.cpu_pool.reset();
        return;
    }
    const bool already_counted = out.cpu_pool == cpu_pool_;
    if (out.rgba.size() >= bytes) {
        if (out.rgba.size() != bytes) {
            out.rgba.resize(bytes);  // shrink only; no new bytes to initialize
        }
        out.cpu_pool = cpu_pool_;
        if (!already_counted) {
            cpu_pool_->NoteFallback(out.rgba.size());
        }
        return;
    }
    if (!out.rgba.empty()) {
        if (out.cpu_pool) {
            out.cpu_pool->Give(std::move(out.rgba));
        } else {
            out.rgba.clear();
        }
    }
    out.cpu_pool = cpu_pool_;
    std::vector<std::uint8_t> buffer = cpu_pool_->Acquire(bytes);
    if (!buffer.empty()) {
        if (buffer.size() != bytes) {
            buffer.resize(bytes);  // the pool only returns size >= request
        }
        out.rgba = std::move(buffer);
    } else {
        // Acquire() counts only a real pool hit. The caller will allocate the
        // vector at the requested size, so record that fallback now: it is a
        // live frame lease like any other, not an invisible allocation.
        out.rgba.clear();
        cpu_pool_->NoteFallback(bytes);
    }
}

// Converts the decoder's own D3D11 NV12/P010 surface to tightly packed RGBA on
// the GPU. swscale costs ~5.8 ms per 1080p frame and the GPU->CPU NV12 transfer
// another 1.4 ms; this path does both in one video-processor blit and reads
// back only the RGBA result that the AI worker needs. Returns false on any
// unsupported configuration so Convert() can fall back to swscale.
bool Decoder::ConvertWithVideoProcessor(const void* frame_ptr, DecodedFrame& out) {
    auto* frame = static_cast<AVFrame*>(const_cast<void*>(frame_ptr));
    if (frame->format != AV_PIX_FMT_D3D11 || !frame->hw_frames_ctx || !frame->data[0]) {
        return false;
    }
    auto* frames = reinterpret_cast<AVHWFramesContext*>(frame->hw_frames_ctx->data);
    if (!frames || !frames->device_ctx) {
        return false;
    }
    auto* hw = frames->device_ctx;
    auto* dev = hw ? static_cast<AVD3D11VADeviceContext*>(hw->hwctx) : nullptr;
    if (!dev || !dev->device || !dev->device_context || !dev->video_device ||
        !dev->video_context) {
        return false;
    }
    auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
    D3D11_TEXTURE2D_DESC td{};
    texture->GetDesc(&td);
    if (td.Format != DXGI_FORMAT_NV12 && td.Format != DXGI_FORMAT_P010) {
        return false;
    }
    const int out_w = frame->width;
    const int out_h = frame->height;
    if (out_w <= 0 || out_h <= 0) {
        return false;
    }

    if (vp_enum_ && vp_in_w_ == static_cast<int>(td.Width) &&
        vp_in_h_ == static_cast<int>(td.Height) && vp_out_w_ == out_w &&
        vp_out_h_ == out_h && vp_in_format_ == static_cast<int>(td.Format)) {
        // Reuse the processor and its output textures.
    } else {
        ReleaseVideoProcessor();
        vp_device_ = dev->video_device;
        vp_context_ = dev->video_context;
        vp_immediate_ = dev->device_context;

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputWidth = td.Width;
        content.InputHeight = td.Height;
        content.OutputWidth = static_cast<UINT>(out_w);
        content.OutputHeight = static_cast<UINT>(out_h);
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        auto* video_device = static_cast<ID3D11VideoDevice*>(vp_device_);
        HRESULT hr = video_device->CreateVideoProcessorEnumerator(
            &content, reinterpret_cast<ID3D11VideoProcessorEnumerator**>(&vp_enum_));
        if (FAILED(hr) || !vp_enum_) {
            ReleaseVideoProcessor();
            return false;
        }
        auto* vp_enum = static_cast<ID3D11VideoProcessorEnumerator*>(vp_enum_);
        UINT in_support = 0;
        UINT out_support = 0;
        if (FAILED(vp_enum->CheckVideoProcessorFormat(td.Format, &in_support)) ||
            !(in_support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) ||
            FAILED(vp_enum->CheckVideoProcessorFormat(DXGI_FORMAT_R8G8B8A8_UNORM, &out_support)) ||
            !(out_support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
            ReleaseVideoProcessor();
            return false;
        }
        hr = video_device->CreateVideoProcessor(
            vp_enum, 0, reinterpret_cast<ID3D11VideoProcessor**>(&vp_processor_));
        if (FAILED(hr) || !vp_processor_) {
            ReleaseVideoProcessor();
            return false;
        }

        D3D11_TEXTURE2D_DESC od{};
        od.Width = static_cast<UINT>(out_w);
        od.Height = static_cast<UINT>(out_h);
        od.MipLevels = 1;
        od.ArraySize = 1;
        od.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        od.SampleDesc.Count = 1;
        od.Usage = D3D11_USAGE_DEFAULT;
        od.BindFlags = D3D11_BIND_RENDER_TARGET;
        hr = dev->device->CreateTexture2D(
            &od, nullptr, reinterpret_cast<ID3D11Texture2D**>(&vp_out_));
        if (FAILED(hr) || !vp_out_) {
            ReleaseVideoProcessor();
            return false;
        }
        // The CPU-output view is tied to vp_out_ and is reused every frame.
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC cached_ovd{};
        cached_ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        cached_ovd.Texture2D.MipSlice = 0;
        hr = video_device->CreateVideoProcessorOutputView(
            static_cast<ID3D11Texture2D*>(vp_out_), vp_enum, &cached_ovd,
            reinterpret_cast<ID3D11VideoProcessorOutputView**>(&vp_out_view_));
        if (FAILED(hr) || !vp_out_view_) {
            ReleaseVideoProcessor();
            return false;
        }
        D3D11_TEXTURE2D_DESC sd = od;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = dev->device->CreateTexture2D(
            &sd, nullptr, reinterpret_cast<ID3D11Texture2D**>(&vp_stage_));
        if (FAILED(hr) || !vp_stage_) {
            ReleaseVideoProcessor();
            return false;
        }
        vp_in_w_ = static_cast<int>(td.Width);
        vp_in_h_ = static_cast<int>(td.Height);
        vp_out_w_ = out_w;
        vp_out_h_ = out_h;
        vp_in_format_ = static_cast<int>(td.Format);
        if (!vp_logged_) {
            std::fprintf(stderr,
                         "[decode] video-processor %s %ux%u -> RGBA %dx%d\n",
                         td.Format == DXGI_FORMAT_P010 ? "P010" : "NV12", td.Width,
                         td.Height, out_w, out_h);
            vp_logged_ = true;
        }
    }

    auto* video_device = static_cast<ID3D11VideoDevice*>(vp_device_);
    auto* video_context = static_cast<ID3D11VideoContext*>(vp_context_);
    auto* vp_enum = static_cast<ID3D11VideoProcessorEnumerator*>(vp_enum_);
    auto* vp = static_cast<ID3D11VideoProcessor*>(vp_processor_);

    // The GPU-only path acquires one lease before writing its slot. If both
    // slots are still owned by queued/presented frames, fall back to the CPU
    // RGBA path for this frame; never wait on the decode thread.
    std::shared_ptr<GpuFrameLease> gpu_lease;
    if (!cpu_pixels_) {
        if (!gpu_ring_ && !gpu_ring_failed_) {
            gpu_ring_ = GpuFrameRing::Create(dev->device, dev->device_context,
                                             out_w, out_h);
            if (!gpu_ring_) {
                gpu_ring_failed_ = true;
                std::fprintf(stderr,
                             "[decode] GPU frame lease ring unavailable; "
                             "using CPU RGBA\n");
            }
        }
        if (gpu_ring_ && gpu_ring_->width() == out_w &&
            gpu_ring_->height() == out_h) {
            gpu_lease = gpu_ring_->TryAcquire();
            if (!gpu_lease && !gpu_lease_pressure_logged_) {
                gpu_lease_pressure_logged_ = true;
                std::fprintf(stderr,
                             "[decode] GPU slots fully leased; CPU fallback for "
                             "pressure frames\n");
            }
        }
    }
    bool gpu_only = gpu_lease != nullptr;
    const int gpu_slot = gpu_only ? gpu_lease->slot() : -1;
    auto* out_tex = gpu_only ? gpu_ring_->texture(gpu_slot)
                             : static_cast<ID3D11Texture2D*>(vp_out_);
    auto* stage = static_cast<ID3D11Texture2D*>(vp_stage_);

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
    ivd.FourCC = 0;
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ivd.Texture2D.MipSlice = 0;
    ivd.Texture2D.ArraySlice = static_cast<UINT>(reinterpret_cast<uintptr_t>(frame->data[1]));
    ID3D11VideoProcessorInputView* in_view = nullptr;
    HRESULT hr = video_device->CreateVideoProcessorInputView(texture, vp_enum, &ivd, &in_view);
    if (FAILED(hr) || !in_view) {
        return false;
    }
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ovd.Texture2D.MipSlice = 0;
    ID3D11VideoProcessorOutputView* out_view = nullptr;
    bool release_out_view = false;
    if (out_tex == static_cast<ID3D11Texture2D*>(vp_out_) && vp_out_view_) {
        out_view = static_cast<ID3D11VideoProcessorOutputView*>(vp_out_view_);
    } else {
        hr = video_device->CreateVideoProcessorOutputView(out_tex, vp_enum, &ovd,
                                                          &out_view);
        if (FAILED(hr) || !out_view) {
            if (gpu_only) {
                // A shared-ring output view is optional; the CPU path uses the
                // already-created vp_out_ view. Do not disable the whole video
                // processor because one shared output format was rejected.
                gpu_only = false;
                gpu_lease.reset();
                out_tex = static_cast<ID3D11Texture2D*>(vp_out_);
                if (vp_out_view_) {
                    out_view = static_cast<ID3D11VideoProcessorOutputView*>(
                        vp_out_view_);
                } else {
                    hr = video_device->CreateVideoProcessorOutputView(
                        out_tex, vp_enum, &ovd, &out_view);
                    release_out_view = SUCCEEDED(hr) && out_view != nullptr;
                }
            }
            if (!out_view) {
                in_view->Release();
                return false;
            }
        } else {
            release_out_view = true;
        }
    }

    // Sample the NV12 luma plane before the colour conversion. The 4 KB
    // readback waits for the already queued decode and the tiny compute
    // dispatch, not for the full-frame RGB blit. If the SRV cannot be created,
    // the GPU-only branch falls back to sampling the RGBA output.
    bool luma_sampled = false;
    bool luma_duplicate = false;
    bool luma_near = false;
    out.sample_source = brp::diag::FrameSampleSource::Unavailable;
    out.sample_zero = brp::diag::kTelemetryUnavailable;
    out.sample_changed = brp::diag::kTelemetryUnavailable;
    out.duplicate_class = brp::diag::DuplicateClass::Unknown;
    out.telemetry_flags |= static_cast<std::uint8_t>(
        brp::diag::kTelemetrySampleUnavailable |
        brp::diag::kTelemetryClassifierEvidenceUnavailable);
    if (gpu_only && GpuDedupEnabled() && td.Format == DXGI_FORMAT_NV12) {
        const auto sample_started = std::chrono::steady_clock::now();
        out.qpc_sample_start = brp::diag::QpcNow();
        luma_sampled = SampleGpuLuma(
            dev->device, texture,
            static_cast<int>(reinterpret_cast<uintptr_t>(frame->data[1])),
            out_w, out_h, sample_scratch_);
        out.qpc_sample_end = brp::diag::QpcNow();
        if (g_decode_probe.enabled) {
            g_decode_probe.sample += DecodeProbe::Ms(
                sample_started, std::chrono::steady_clock::now());
        }
        if (luma_sampled) {
            if (!luma_sample_logged_) {
                luma_sample_logged_ = true;
                std::fprintf(stderr, "[decode] GPU luma dedup active\n");
            }
            luma_duplicate = ClassifySampleFrom(
                sample_scratch_, kSampleGpuLuma, luma_near, &out);
        } else if (!luma_fallback_logged_) {
            luma_fallback_logged_ = true;
            std::fprintf(stderr,
                         "[decode] GPU luma sample unavailable; using RGBA "
                         "fallback\n");
        }
    }

    RECT source_rect{0, 0, out_w, out_h};
    RECT dest_rect{0, 0, out_w, out_h};
    video_context->VideoProcessorSetStreamFrameFormat(
        vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    video_context->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &source_rect);
    video_context->VideoProcessorSetOutputTargetRect(vp, TRUE, &dest_rect);
    video_context->VideoProcessorSetStreamOutputRate(
        vp, 0, D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL, FALSE, nullptr);
    video_context->VideoProcessorSetStreamAutoProcessingMode(vp, 0, FALSE);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
    in_cs.Usage = 0;   // playback
    in_cs.RGB_Range = 0;
    in_cs.YCbCr_Matrix =
        (frame->colorspace == AVCOL_SPC_BT709 || frame->colorspace == AVCOL_SPC_BT2020_NCL ||
         frame->colorspace == AVCOL_SPC_BT2020_CL)
            ? 1
            : 0;
    in_cs.YCbCr_xvYCC = 0;
    in_cs.Nominal_Range = frame->color_range == AVCOL_RANGE_JPEG
                              ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                              : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    video_context->VideoProcessorSetStreamColorSpace(vp, 0, &in_cs);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
    out_cs.Usage = 0;
    out_cs.RGB_Range = 0;  // full-range RGB
    out_cs.YCbCr_Matrix = 0;
    out_cs.YCbCr_xvYCC = 0;
    out_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    video_context->VideoProcessorSetOutputColorSpace(vp, &out_cs);

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.PastFrames = 0;
    stream.FutureFrames = 0;
    stream.pInputSurface = in_view;
    hr = video_context->VideoProcessorBlt(vp, out_view, 0, 1, &stream);
    if (release_out_view) {
        out_view->Release();
    }
    in_view->Release();
    if (FAILED(hr)) {
        return false;
    }

    if (gpu_only) {
        const std::uint64_t fence_value = gpu_ring_->Signal();
        if (fence_value == 0) {
            // The blit may have queued, but without a completion signal the
            // consumer must not sample it. Keep the lease until this same
            // context has copied the result to staging, then use the CPU path.
            gpu_only = false;
        } else {
            out.rgba.clear();
            out.content_hash = 0;
            out.duplicate = false;
            out.near_duplicate = false;
            if (luma_sampled) {
                out.duplicate = luma_duplicate;
                out.near_duplicate = luma_near;
            } else {
                auto* immediate =
                    static_cast<ID3D11DeviceContext*>(vp_immediate_);
                const auto sample_started = std::chrono::steady_clock::now();
                out.qpc_sample_start = brp::diag::QpcNow();
                const bool sampled =
                    GpuDedupEnabled() &&
                    gpu_sampler_.Sample(dev->device, immediate,
                                        gpu_ring_->srv(gpu_slot), out_w, out_h,
                                        sample_scratch_);
                out.qpc_sample_end = brp::diag::QpcNow();
                if (g_decode_probe.enabled) {
                    g_decode_probe.sample += DecodeProbe::Ms(
                        sample_started, std::chrono::steady_clock::now());
                }
                if (sampled) {
                    out.duplicate = ClassifySampleFrom(
                        sample_scratch_, kSampleGpuRgba, out.near_duplicate,
                        &out);
                } else {
                    // Without a reliable sample the frame must stay unique; a
                    // stale classifier state could otherwise drop it.
                    content_classifier_.Reset();
                }
            }
            out.gpu_view = gpu_ring_->srv(gpu_slot);
            out.gpu_shared = gpu_ring_->shared_handle(gpu_slot);
            out.gpu_fence = gpu_ring_->fence_handle();
            out.gpu_fence_value = fence_value;
            out.gpu_lease = std::move(gpu_lease);
            out.width = out_w;
            out.height = out_h;
            out.pq = false;
            width_ = out_w;
            height_ = out_h;
            ++frame_count_;
            return true;
        }
    }

    out.gpu_view = nullptr;
    out.gpu_shared = nullptr;
    out.gpu_fence = nullptr;
    out.gpu_fence_value = 0;
    out.gpu_lease.reset();
    auto* immediate = static_cast<ID3D11DeviceContext*>(vp_immediate_);
    immediate->CopyResource(stage, out_tex);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = immediate->Map(stage, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        return false;
    }
    const size_t row = static_cast<size_t>(out_w) * 4;
    EnsureCpuFrame(out, row * static_cast<size_t>(out_h));
    out.rgba.resize(row * static_cast<size_t>(out_h));
    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    for (int y = 0; y < out_h; ++y) {
        std::memcpy(out.rgba.data() + row * static_cast<size_t>(y),
                    src + static_cast<size_t>(mapped.RowPitch) * static_cast<size_t>(y), row);
    }
    immediate->Unmap(stage, 0);
    out.qpc_sample_start = brp::diag::QpcNow();
    SampleFrameGray(out.rgba.data(), out_w, out_h, sample_scratch_);
    out.content_hash = 0;
    out.duplicate = ClassifySample(sample_scratch_, out.near_duplicate, &out);
    out.qpc_sample_end = brp::diag::QpcNow();
    out.width = out_w;
    out.height = out_h;
    out.pq = false;
    width_ = out_w;
    height_ = out_h;
    ++frame_count_;
    return true;
}

bool Decoder::Convert(const void* frame_ptr, DecodedFrame& out) {
    // A reused output object must not keep a previous GPU lease or raw handle
    // when this frame takes the software path.
    out.gpu_view = nullptr;
    out.gpu_shared = nullptr;
    out.gpu_fence = nullptr;
    out.gpu_fence_value = 0;
    out.gpu_lease.reset();
    // Sampling evidence starts unavailable and is filled by whichever
    // classifier path actually runs for this frame.
    out.sample_source = brp::diag::FrameSampleSource::Unavailable;
    out.sample_zero = brp::diag::kTelemetryUnavailable;
    out.sample_changed = brp::diag::kTelemetryUnavailable;
    out.duplicate_class = brp::diag::DuplicateClass::Unknown;
    out.telemetry_flags |= static_cast<std::uint8_t>(
        brp::diag::kTelemetrySampleUnavailable |
        brp::diag::kTelemetryClassifierEvidenceUnavailable);
    auto* frame = static_cast<AVFrame*>(const_cast<void*>(frame_ptr));
    AVFrame* source = frame;

    if (const char* vp_env = std::getenv("BRP_DECODE_VP")) {
        vp_enabled_ = std::strcmp(vp_env, "0") != 0;
    }
    // The video processor is an 8-bit SDR path. Only use it when the frame is
    // positively known to be 8-bit NV12 SDR. A P010 frame with missing VUI,
    // HLG/PQ, or BT.2020 must take the swscale path instead of being silently
    // converted to RGBA8.
    AVHWFramesContext* hw_frames =
        frame->hw_frames_ctx
            ? reinterpret_cast<AVHWFramesContext*>(frame->hw_frames_ctx->data)
            : nullptr;
    const bool vp_sdr_format = hw_frames && hw_frames->sw_format == AV_PIX_FMT_NV12;
    const bool vp_sdr_trc = frame->color_trc == AVCOL_TRC_BT709 ||
                            frame->color_trc == AVCOL_TRC_SMPTE170M ||
                            frame->color_trc == AVCOL_TRC_UNSPECIFIED;
    const bool vp_sdr_space = frame->colorspace == AVCOL_SPC_BT709 ||
                              frame->colorspace == AVCOL_SPC_SMPTE170M ||
                              frame->colorspace == AVCOL_SPC_UNSPECIFIED;
    const bool vp_sdr_primaries = frame->color_primaries != AVCOL_PRI_BT2020;
    out.color_primaries = static_cast<int>(frame->color_primaries);
    out.color_trc = static_cast<int>(frame->color_trc);
    out.colorspace = static_cast<int>(frame->colorspace);
    out.color_range = static_cast<int>(frame->color_range);
    out.bit_depth =
        hw_frames && (hw_frames->sw_format == AV_PIX_FMT_P010 ||
                      hw_frames->sw_format == AV_PIX_FMT_YUV420P10)
            ? 10
            : 8;
    const bool hdr_transfer = frame->color_trc == AVCOL_TRC_SMPTE2084 ||
                              frame->color_trc == AVCOL_TRC_ARIB_STD_B67;
    const bool complete_hdr10 = frame->color_trc == AVCOL_TRC_SMPTE2084 &&
                                (frame->colorspace == AVCOL_SPC_BT2020_NCL ||
                                 frame->colorspace == AVCOL_SPC_BT2020_CL) &&
                                frame->color_primaries == AVCOL_PRI_BT2020;
    out.hdr_unknown = hdr_transfer && !complete_hdr10;
    static bool vp_skip_logged = false;
    if (!vp_sdr_format || !vp_sdr_trc || !vp_sdr_space || !vp_sdr_primaries) {
        if (!vp_skip_logged) {
            vp_skip_logged = true;
            std::fprintf(stderr,
                         "[decode] video-processor SDR gate: format=%s trc=%d "
                         "space=%d primaries=%d -> swscale\n",
                         hw_frames && hw_frames->sw_format != AV_PIX_FMT_NONE &&
                                 av_get_pix_fmt_name(hw_frames->sw_format)
                             ? av_get_pix_fmt_name(hw_frames->sw_format)
                             : "unknown",
                         static_cast<int>(frame->color_trc),
                         static_cast<int>(frame->colorspace),
                         static_cast<int>(frame->color_primaries));
        }
    }
    if (vp_enabled_ && !vp_failed_ && frame->hw_frames_ctx &&
        frame->format == AV_PIX_FMT_D3D11 && vp_sdr_format && vp_sdr_trc &&
        vp_sdr_space && vp_sdr_primaries) {
        const auto vp_started = std::chrono::steady_clock::now();
        if (ConvertWithVideoProcessor(frame, out)) {
            if (g_decode_probe.enabled) {
                g_decode_probe.vp += DecodeProbe::Ms(vp_started,
                                                      std::chrono::steady_clock::now());
            }
            return true;
        }
        // One failure is enough: swscale stays the safe path for this session.
        vp_failed_ = true;
        ReleaseVideoProcessor();
        std::fprintf(stderr, "[decode] video-processor unavailable, using swscale\n");
    }

    const auto transfer_started = std::chrono::steady_clock::now();
    if (frame->hw_frames_ctx) {
        if (!sw_frame_) {
            sw_frame_ = av_frame_alloc();
        }
        av_frame_unref(Frm(sw_frame_));
        if (av_hwframe_transfer_data(Frm(sw_frame_), frame, 0) < 0) {
            return false;
        }
        source = Frm(sw_frame_);
    }
    const auto transfer_done = std::chrono::steady_clock::now();
    if (g_decode_probe.enabled) {
        g_decode_probe.transfer += DecodeProbe::Ms(transfer_started, transfer_done);
    }

    out.width = source->width;
    out.height = source->height;
    out.pq = source->color_trc == AVCOL_TRC_SMPTE2084 &&
             (source->colorspace == AVCOL_SPC_BT2020_NCL ||
              source->colorspace == AVCOL_SPC_BT2020_CL) &&
             source->color_primaries == AVCOL_PRI_BT2020;
    const std::size_t output_bytes =
        static_cast<size_t>(source->width) * source->height * 4;
    EnsureCpuFrame(out, output_bytes);
    out.rgba.resize(output_bytes);
    const auto resize_done = std::chrono::steady_clock::now();
    if (g_decode_probe.enabled) {
        g_decode_probe.resize += DecodeProbe::Ms(transfer_done, resize_done);
    }

    // Chroma upsampling and the YUV->RGBA colour conversion are pure per-row
    // work, and swscale is single threaded: at 1080p this box spends ~5.8 ms
    // per frame in it, on the latency path of every frame. The frame is split
    // into even horizontal slices; each worker owns its own SwsContext (created
    // for the full frame, so the vertical filter reads across slice edges) and
    // scales its band with srcSliceY.
    int sws_flags = SWS_BICUBIC;
    if (chroma_quality_ == 0) {
        sws_flags = SWS_BILINEAR;
    } else if (chroma_quality_ == 2) {
        sws_flags = SWS_LANCZOS | SWS_ACCURATE_RND;
    }

    scaler_ = sws_getCachedContext(Sws(scaler_), source->width, source->height,
                                   static_cast<AVPixelFormat>(source->format), source->width,
                                   source->height, AV_PIX_FMT_RGBA, sws_flags, nullptr,
                                   nullptr, nullptr);
    if (!scaler_) {
        return false;
    }

    // Explicit colour handling: the stream is limited-range BT.709 (BT.2020 for
    // HDR). Without this swscale assumes BT.601 limited and colours wash out.
    const int* src_coeffs = sws_getCoefficients(SWS_CS_ITU709);
    switch (source->colorspace) {
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL:
            src_coeffs = sws_getCoefficients(SWS_CS_BT2020);
            break;
        case AVCOL_SPC_SMPTE170M:
        case AVCOL_SPC_BT470BG:
            src_coeffs = sws_getCoefficients(SWS_CS_ITU601);
            break;
        default:
            break;
    }
    const int src_range = source->color_range == AVCOL_RANGE_JPEG ? 1 : 0;
    auto apply_colorspace = [&](SwsContext* ctx) {
        sws_setColorspaceDetails(ctx, src_coeffs, src_range,
                                 sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
    };
    apply_colorspace(Sws(scaler_));

    // sws_scale is single threaded, and its slice API is not safe to drive from
    // several contexts at once: a slice that starts in the middle of the frame
    // reads across the slice edge, and a slice-local buffer loses the frame edge
    // handling at the bottom (measured both, so the parallel path was removed).
    // Bicubic is also the fastest option on this machine (bilinear and lanczos
    // both cost more), so one call is what stays.
    uint8_t* dst[4] = {out.rgba.data(), nullptr, nullptr, nullptr};
    int dst_linesize[4] = {source->width * 4, 0, 0, 0};
    sws_scale(Sws(scaler_), source->data, source->linesize, 0, source->height, dst, dst_linesize);
    out.gpu_view = nullptr;
    out.gpu_shared = nullptr;
    out.qpc_sample_start = brp::diag::QpcNow();
    SampleFrameGray(out.rgba.data(), out.width, out.height, sample_scratch_);
    out.content_hash = 0;
    out.duplicate = ClassifySample(sample_scratch_, out.near_duplicate, &out);
    out.qpc_sample_end = brp::diag::QpcNow();
    width_ = out.width;
    height_ = out.height;
    ++frame_count_;
    return true;
}

bool Decoder::Next(DecodedFrame& out, std::string& error) {
    if (!codec_) {
        error = "decoder not open";
        return false;
    }

    while (true) {
        if (Drain(out)) {
            return true;
        }

        const int read = av_read_frame(Fmt(format_), Pkt(packet_));
        if (read < 0) {
            avcodec_send_packet(Ctx(codec_), nullptr);
            if (Drain(out)) {
                return true;
            }
            error = "end of stream";
            return false;
        }

        if (Pkt(packet_)->stream_index == stream_index_) {
            if (avcodec_send_packet(Ctx(codec_), Pkt(packet_)) < 0) {
                av_packet_unref(Pkt(packet_));
                error = "send packet failed";
                return false;
            }
        }
        av_packet_unref(Pkt(packet_));
    }
}

}  // namespace brp::media
