// Decodes a file (or raw Annex-B stream) through libavcodec and reports timing.
#include "media/decoder.h"

#include <windows.h>

#include <d3d11.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <deque>
#include <thread>

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) {
        std::printf(
            "usage: decode_probe <file> [--gpu-only] [--release] [--realtime]\n");
        return 2;
    }
    bool gpu_only = false;
    bool release_frames = false;
    bool realtime = false;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--gpu-only") == 0) {
            gpu_only = true;
        } else if (std::strcmp(argv[i], "--release") == 0) {
            release_frames = true;
        } else if (std::strcmp(argv[i], "--realtime") == 0) {
            realtime = true;
        } else {
            std::printf("unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    if (gpu_only) {
        D3D_FEATURE_LEVEL level{};
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                           D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        if (FAILED(::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       flags, nullptr, 0, D3D11_SDK_VERSION,
                                       &device, &level, &context))) {
            std::printf("D3D11CreateDevice failed\n");
            return 1;
        }
    }

    brp::media::Decoder decoder;
    if (gpu_only) {
        decoder.SetExternalDevice(device.Get(), context.Get());
        decoder.SetCpuPixels(false);
    }
    std::string error;
    if (!decoder.Open(argv[1], error)) {
        std::printf("open failed: %s\n", error.c_str());
        return 1;
    }
    if (const char* chroma = std::getenv("BRP_DECODE_CHROMA")) {
        decoder.SetChromaQuality(std::atoi(chroma));
    }

    std::printf("codec     %s\nresolution %dx%d\n", decoder.codec_name().c_str(), decoder.width(),
                decoder.height());

    brp::media::DecodedFrame frame;
    int frames = 0;
    int duplicates = 0;
    int near_duplicates = 0;
    int leased = 0;
    int lease_pressure_fallbacks = 0;
    bool premature_reuse = false;
    std::deque<brp::media::DecodedFrame> held;
    unsigned long long hash = 1469598103934665603ull;
    const auto start = std::chrono::steady_clock::now();
    auto next_frame_at = start;
    constexpr auto kFramePeriod = std::chrono::microseconds(16667);
    while (decoder.Next(frame, error)) {
        ++frames;
        if (frame.duplicate) {
            ++duplicates;
        }
        if (frame.near_duplicate) {
            ++near_duplicates;
        }
        // FNV-1a over every decoded byte, so a slice split that drops or
        // duplicates rows shows up even when the timing looks right.
        for (unsigned char byte : frame.rgba) {
            hash ^= byte;
            hash *= 1099511628211ull;
        }
        if (gpu_only) {
            if (frame.gpu_lease) {
                ++leased;
                if (release_frames) {
                    // Release the lease immediately so every frame exercises
                    // the GPU-only path instead of the pressure fallback.
                    frame = brp::media::DecodedFrame{};
                } else {
                    if (held.size() >= 3) {
                        premature_reuse = true;
                    }
                    held.push_back(std::move(frame));
                }
            } else if (!release_frames && held.size() >= 3) {
                // All ring slots are leased: this frame must have used the CPU
                // fallback. Release one consumer so the next frame can lease.
                ++lease_pressure_fallbacks;
                held.pop_front();
            }
        } else if (release_frames) {
            // Simulate the queue consuming and destroying every frame, so the
            // next decode exercises the pool hit path rather than reusing the
            // caller's vector in place.
            frame = brp::media::DecodedFrame{};
        }
        if (realtime) {
            next_frame_at += kFramePeriod;
            std::this_thread::sleep_until(next_frame_at);
        }
    }
    const auto pool_stats = decoder.cpu_pool_stats();
    std::printf("cpu-pool  hits %llu misses %llu returns %llu drops %llu "
                "free %llu retained %llu bytes outstanding %llu peak %llu\n",
                static_cast<unsigned long long>(pool_stats.hits),
                static_cast<unsigned long long>(pool_stats.misses),
                static_cast<unsigned long long>(pool_stats.returns),
                static_cast<unsigned long long>(pool_stats.drops),
                static_cast<unsigned long long>(pool_stats.free_buffers),
                static_cast<unsigned long long>(pool_stats.retained_bytes),
                static_cast<unsigned long long>(pool_stats.outstanding),
                static_cast<unsigned long long>(pool_stats.peak_outstanding));
    if (gpu_only) {
        std::printf("gpu-leases %d pressure-fallbacks %d premature %d\n", leased,
                    lease_pressure_fallbacks, premature_reuse ? 1 : 0);
        // Retire outstanding leases before closing the decoder, then close the
        // decoder while a lease is still held to exercise the disconnect path.
        if (!held.empty()) {
            decoder.Close();
            held.clear();
        }
        if (!release_frames &&
            (leased == 0 || lease_pressure_fallbacks == 0 || premature_reuse)) {
            std::printf("gpu-only lease test FAILED\n");
            return 3;
        }
    }
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
            .count();

    std::printf("frames    %d\n", frames);
    std::printf("duplicates %d\n", duplicates);
    std::printf("near       %d\n", near_duplicates);
    std::printf("hash      %016llx\n", hash);
    if (frames > 0) {
        std::printf("total     %.1f ms   (%.2f ms/frame, %.0f fps)\n", ms, ms / frames,
                    1000.0 * frames / ms);
        std::printf("last      %dx%d rgba\n", decoder.width(), decoder.height());
    }
    return frames > 0 ? 0 : 3;
}
